// SPDX-License-Identifier: Apache-2.0
// The real transport queue feeds a memory-only endpoint. No Windows API.
#include "../src/platform/wasapi_session.hpp"
#include "fixtures/dts_audio.hpp"
#include "fixtures/ffmpeg/dependent_frame.hpp"
#include "fixtures/hdmi_mat.hpp"

#include <ooa/truehd_decoder.hpp>

#include <cstdlib>
#include <iostream>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>

namespace {
using namespace ooa::wasapi;
using State = Output::State;
using Bytes = std::vector<std::uint8_t>;
// Hosts can take &Output::start without spelling a pointer type.
using Start = Output::Status (Output::*)(const wchar_t*, ooa_transport*, Output::Settings);
using StartWithSubformat = Output::Status (Output::*)(const wchar_t*, ooa_transport*,
                                                     Output::Settings, Output::Subformat);
static_assert(std::is_same_v<decltype(&Output::start), Start>);
static_assert(std::is_same_v<decltype(&Output::start_with_subformat), StartWithSubformat>);
static_assert(std::is_same_v<decltype(&Output::resume_programme), Start>);
static_assert(std::is_same_v<decltype(&Output::resume_programme_with_subformat), StartWithSubformat>);

constexpr Output::Settings mono{48000, 4};
constexpr Output::Settings stereo{48000, 3};

void check(bool ok, const char* expression, int line) {
    if (!ok) {
        std::cerr << line << ": " << expression << '\n';
        std::exit(1);
    }
}
#define CHECK(expr) check((expr), #expr, __LINE__)

struct Source {
    ooa_transport_api_v1 api{};
    ooa_transport* queue{};
    Bytes wire;

    explicit Source(unsigned format = OOA_TRANSPORT_AC3) {
        CHECK(ooa_transport_get_api(1, 5, sizeof(api), &api) == OOA_TRANSPORT_OK);
        CHECK((format ? api.create(format, &queue) : api.create_dts_uhd(8, 8, 4, &queue)) == OOA_TRANSPORT_OK);
        CHECK(api.prepare_output(queue, 8) == OOA_TRANSPORT_OK);
    }
    ~Source() { api.destroy(queue); }

    void append(const auto& result) {
        for (unsigned i = 0; i < result.burst_count; ++i) {
            const auto& b = result.bursts[i];
            wire.insert(wire.end(), b.bytes, b.bytes + b.byte_count);
        }
    }
    void push(const Bytes& au) {
        ooa_transport_sequence result{};
        CHECK(api.push_sequence(queue, au.data(), static_cast<unsigned>(au.size()), &result) == OOA_TRANSPORT_OK);
        append(result);
    }
    void finish() {
        ooa_transport_result result{};
        CHECK(api.finish(queue, &result) == OOA_TRANSPORT_OK);
        append(result);
    }
};

struct Endpoint {
    static constexpr int not_aligned = -1, unsupported = -2, disconnected = -3, timed_out = -4,
                         wait_failed = -5, buffer_error = -6;
    static State failure(int hr) {
        if (hr == disconnected) return State::interrupted;
        if (hr == timed_out) return State::timeout;
        if (hr == unsupported) return State::unsupported_format;
        return State::unavailable;
    }

    std::uint32_t frames{512}, aligned{}, stride{};
    std::array<std::uint8_t, 52> descriptor{};
    std::wstring id;
    std::vector<std::int64_t> periods;
    Bytes packet, received;
    unsigned opens{}, reactivations{}, starts{}, stops{}, gets{}, releases{}, waits{}, polls{}, reads{};
    int open_error{}, wait_error{}, get_error{}, release_error{}, stop_error{}, position_error{}, imprecise{};
    bool active{}, acquired{};
    std::uint64_t ticks{}, qpc{};
    int open(const wchar_t* name, const std::array<std::uint8_t, 52>& format) {
        ++opens;
        CHECK(!active);
        id = name;
        descriptor = format;
        stride = ooa::iec::word(format, 12);
        received.clear();
        ticks = qpc = 0;
        return open_error;
    }
    int minimum_period(std::int64_t& value) { value = 40000; return 0; }
    int initialize(std::int64_t value) {
        periods.push_back(value);
        return aligned && !reactivations ? not_aligned : 0;
    }
    int reactivate() { ++reactivations; return 0; }
    int size(std::uint32_t& value) { value = aligned && !reactivations ? aligned : frames; return 0; }
    int connect(std::uint64_t& frequency) {
        packet.resize(frames * stride);
        const unsigned rate = ooa::iec::word(descriptor, 4) | (ooa::iec::word(descriptor, 6) << 16);
        frequency = rate * 3;
        return 0;
    }
    int get_buffer(unsigned count, std::uint8_t*& data) {
        CHECK(count == frames && !acquired && (active || received.empty()));
        ++gets;
        if (get_error) return get_error;
        acquired = true;
        data = packet.data();
        return 0;
    }
    int release_buffer(unsigned count) {
        CHECK(count == frames && acquired);
        acquired = false;
        ++releases;
        if (release_error) return release_error;
        received.insert(received.end(), packet.begin(), packet.end());
        return 0;
    }
    int cancel_prefill(unsigned count) {
        CHECK(count == frames && acquired && !active && received.empty());
        acquired = false;
        return release_error;
    }
    int start() {
        CHECK(!active && received == packet && !acquired);
        ++starts;
        active = true;
        return 0;
    }
    int wait(unsigned) {
        CHECK(active);
        ++waits;
        ticks = 3 * (received.size() / stride - frames);
        return wait_error;
    }
    int position(std::uint64_t& value, std::uint64_t& timestamp) {
        ++reads;
        value = ticks;
        timestamp = ++qpc;
        if (imprecise > 0) { --imprecise; return 1; } // S_FALSE still supplies both values.
        return position_error;
    }
    void wait_for_clock() { ++polls; ticks = 3 * received.size() / stride; }
    int stop() {
        CHECK(active && !acquired);
        ++stops;
        active = false;
        return stop_error;
    }
    void close() { CHECK(!active && !acquired); }
};

void deliver(Source& source, Output::Settings settings, unsigned frames) {
    source.finish();
    std::istringstream input(std::string(source.wire.begin(), source.wire.end()));
    const auto stream = ooa::iec::inspect_bursts(input);
    CHECK(stream.error.empty());
    Endpoint device;
    device.frames = frames;
    Session session(device);
    // A rejected request must leave frame zero available for negotiation.
    if (stream.source_channels) {
        auto wrong = settings;
        wrong.speaker_mask = stream.source_channels == 1 ? stereo.speaker_mask : mono.speaker_mask;
        CHECK(session.start(L"selected", source.queue, wrong).state == State::unsupported_format);
    }
    if (stream.source_rate_hz) {
        auto wrong = settings;
        wrong.content_rate_hz *= 2;
        CHECK(session.start(L"selected", source.queue, wrong).state == State::unsupported_format);
    }
    CHECK(!device.opens);
    auto status = session.start(L"selected", source.queue, settings);
    CHECK(status.state == State::running && status.buffer_frames == frames);
    CHECK(device.descriptor == describe(stream, {settings.content_rate_hz, settings.speaker_mask}));
    CHECK(device.id == L"selected" && status.carrier_rate_hz == stream.rate_hz);
    CHECK(status.submitted_frames == frames && !device.waits);
    CHECK(session.start(L"other", source.queue, settings).state == State::busy);
    CHECK(device.opens == 1 && device.id == L"selected");
    device.imprecise = 1;
    while (status.state == State::running) status = session.pump(1000);
    CHECK(status.state == State::drained && !status.hresult && !status.trailing_frames);
    CHECK(status.submitted_frames == stream.carrier_frames() && device.received == source.wire);
    CHECK(status.clock_position == stream.carrier_frames() * 3 && status.clock_frequency == stream.rate_hz * 3);
    CHECK(device.polls == 1 && device.reads == device.waits + 2);
    CHECK(device.gets == device.releases && device.gets == device.waits);
    CHECK(session.stop().state == State::drained && device.stops == 1);
}

void carriers() {
    Source ac3;
    auto frame = eac3_fixture::ac3_mono();
    for (unsigned i = 0; i < 3; ++i) {
        frame[5] = static_cast<std::uint8_t>(0x40 + i);
        ac3.push(frame);
    }
    deliver(ac3, {48000, 4, 0, 0, 4608}, 1152); // A packet straddles two different periods.

    Source eac3;
    eac3.push(eac3_fixture::mono_frame(6, false, false).bytes);
    deliver(eac3, mono, 2048);

    Source core(OOA_TRANSPORT_DTS_CORE);
    core.push(dts_fixture::core());
    core.push(dts_fixture::core(384, false, 16, 13, false, {32, 0}));
    deliver(core, stereo, 768);

    auto unit = dts_fixture::core(1024);
    const auto exss = dts_fixture::exss(2, 16, true);
    unit.insert(unit.end(), exss.begin(), exss.end());
    Source hd(OOA_TRANSPORT_DTS_HD);
    hd.push(unit);
    Endpoint device;
    Session session(device);
    // DTS-HD HBR and TrueHD can have identical carrier clocks and channel counts.
    CHECK(session.start(L"id", hd.queue, stereo, Output::Subformat::mat_2_1).state == State::unsupported_format);
    CHECK(!device.opens);
    deliver(hd, stereo, 1024);

    Source mat(OOA_TRANSPORT_TRUEHD_MAT);
    mat.push(hdmi_fixture::major_sync());
    deliver(mat, stereo, 1280);

    Source two(OOA_TRANSPORT_DTS_HD_2CH);
    two.push(unit);
    CHECK(session.start(L"id", two.queue, stereo).state == State::unsupported_format);
    Source uhd(0);
    Bytes sync{0x40,0x41,0x1b,0xf2,0x2a,0x18,0x03,0x20,0x60,0x73,0x6e};
    for (unsigned i = 11; i < 26; ++i) sync.push_back(static_cast<std::uint8_t>(i));
    uhd.push(sync);
    CHECK(session.start(L"id", uhd.queue, stereo).state == State::unsupported_format);
    Source mismatch;
    CHECK(session.start(L"id", mismatch.queue, mono).state == State::invalid_source);
    mismatch.push(frame);
    CHECK(session.start(L"id", mismatch.queue, {44100, 4}).state == State::unsupported_format);
    CHECK(!device.opens);
    CHECK(session.start(L"id", mismatch.queue, mono).state == State::running);
    CHECK(session.stop().state == State::stopped);
    CHECK(session.start(L"id", mismatch.queue, mono).state == State::invalid_source);
    CHECK(device.opens == 1);
}

void probe_formats() {
    using enum Output::Subformat;
    using enum Output::Probe::Result;
    struct Selected : Endpoint {
        bool opened{};
        int period_error{};
        unsigned queries{};
        int open(const wchar_t* name, const std::array<std::uint8_t, 52>& format) {
            CHECK(!opened);
            opened = true;
            return Endpoint::open(name, format);
        }
        int minimum_period(std::int64_t& value) {
            ++queries;
            Endpoint::minimum_period(value);
            return period_error;
        }
        void close() {
            opened = false;
            Endpoint::close();
        }
    } device;
    Session session(device);
    Source mat(OOA_TRANSPORT_TRUEHD_MAT);
    CHECK(session.probe(L"id", mat.queue, stereo).result == invalid_source);
    for (const auto& unit : hdmi_fixture::mat_units()) mat.push(unit);
    mat.finish();
    CHECK(session.probe(L"id", mat.queue, stereo, ddplus_atmos).result == invalid_request);
    CHECK(session.probe(L"id", mat.queue, {44100, 3}, mat_2_1).result == invalid_request);
    CHECK(!device.opens);

    // The endpoint accepts 2.1, rejects 1.0 and loses timing on 2.0.
    // None of these answers implies another version's acceptance.
    device.open_error = Endpoint::unsupported;
    auto result = session.probe(L"id", mat.queue, stereo, mat_1_0);
    CHECK(result.result == unsupported && result.hresult == Endpoint::unsupported);
    CHECK(!device.opened && !device.queries && !result.minimum_period_100ns);
    const auto baseline = device.descriptor;
    CHECK(ooa::iec::word(baseline, 24) == 0x0c);
    device.open_error = 0;
    device.period_error = Endpoint::disconnected;
    result = session.probe(L"id", mat.queue, stereo, mat_2_0);
    CHECK(result.result == supported && result.hresult == Endpoint::disconnected);
    CHECK(!device.opened && !result.minimum_period_100ns);
    auto expected = baseline;
    expected[25] = 1;
    CHECK(device.descriptor == expected);
    device.period_error = 0;
    result = session.probe(L"id", mat.queue, stereo, mat_2_1);
    CHECK(result.result == supported && !result.hresult && result.minimum_period_100ns == 40000);
    expected[25] = 3;
    CHECK(device.descriptor == expected && device.queries == 2 && !device.opened);
    device.period_error = Endpoint::disconnected;
    const auto lost = session.start(L"lost", mat.queue, stereo);
    CHECK(lost.state == State::interrupted && lost.hresult == Endpoint::disconnected);
    CHECK(device.descriptor == baseline && !device.opened);
    CHECK(device.periods.empty() && device.packet.empty() && !device.gets && !device.starts);
    ooa_transport_period first{};
    CHECK(mat.api.peek_output(mat.queue, &first) == OOA_TRANSPORT_OK && !first.first_carrier_frame);

    // start() negotiates the original descriptor afresh on the selected endpoint.
    device.period_error = 0;
    device.frames = 2304;
    auto status = session.start(L"new", mat.queue, stereo);
    CHECK(status.state == State::running && device.id == L"new" && device.descriptor == baseline);
    CHECK(session.probe(L"id", mat.queue, stereo, mat_2_1).result == busy);
    CHECK(device.opened && device.opens == 5);
    while (status.state == State::running) status = session.pump(1000);
    CHECK(status.state == State::drained && !device.opened && device.received == mat.wire);

    Source ddp;
    ddp.push(eac3_fixture::mono_frame(6, false, false).bytes);
    CHECK(session.probe(L"id", ddp.queue, mono, mat_1_0).result == invalid_request);
    device.open_error = Endpoint::disconnected;
    result = session.probe(L"id", ddp.queue, mono);
    CHECK(result.result == unavailable && result.hresult == Endpoint::disconnected);
    CHECK(!device.opened && ooa::iec::word(device.descriptor, 24) == 0x0a);
    device.open_error = 0;
    CHECK(session.probe(L"id", ddp.queue, mono, ddplus_atmos).result == supported);
    CHECK(!device.opened && ooa::iec::word(device.descriptor, 24) == 0x10a);
    CHECK(session.stop().state == State::drained);
}

void truehd_subformats() {
    using enum Output::Subformat;
    // A single exact descriptor is available. Change the accepted GUID
    // when the route changes, independently of the last probe.
    struct MatEndpoint : Endpoint {
        std::uint16_t subtype{0x30c};
        int open(const wchar_t* name, const std::array<std::uint8_t, 52>& format) {
            Endpoint::open(name, format);
            return ooa::iec::word(format, 24) == subtype ? 0 : unsupported;
        }
    } device;
    Session session(device);
    constexpr Output::Settings settings{96000, 0x63f};
    const auto units = hdmi_fixture::surround96();
    ooa::TruehdDecoder decoder;
    for (const auto& unit : units) {
        const auto frame = decoder.push(unit);
        CHECK(frame.status == ooa::TruehdStatus::unit_ready && frame.sample_rate == 96000);
        CHECK(frame.frames == 80 && frame.channels == 8);
        for (unsigned i = 0; i < frame.frames * frame.channels; ++i)
            CHECK(frame.pcm[i] == static_cast<int>(i % 8) + 1);
    }
    CHECK(decoder.finish().status == ooa::TruehdStatus::end);

    Source source(OOA_TRANSPORT_TRUEHD_MAT);
    const auto refill = [&] {
        CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
        source.wire.clear();
        for (const auto& unit : units) source.push(unit);
        source.finish();
        CHECK(source.wire.size() == 3 * 61440);
    };
    refill();
    CHECK(session.start(L"id", source.queue, {48000, 0x63f}, mat_2_1).state == State::unsupported_format);
    CHECK(!device.opens);
    CHECK(session.probe(L"id", source.queue, settings, mat_2_1).result == Output::Probe::Result::supported);
    const auto expected = device.descriptor;
    auto status = session.start(L"id", source.queue, settings);
    CHECK(status.state == State::unsupported_format && status.hresult == Endpoint::unsupported);
    CHECK(ooa::iec::word(device.descriptor, 24) == 0x0c && device.opens == 2);
    CHECK(device.periods.empty() && !device.gets);

    // Realignment, packets straddling IEC periods and a hot switch attempt.
    device.frames = device.aligned = 2304;
    status = session.start(L"id", source.queue, settings, mat_2_1);
    CHECK(status.state == State::running && device.reactivations == 1);
    CHECK(device.descriptor == expected && status.carrier_rate_hz == 192000);
    CHECK(session.start(L"other", source.queue, settings, mat_1_0).state == State::busy);
    CHECK(session.pump(1000).state == State::running);
    device.wait_error = Endpoint::disconnected;
    status = session.pump(1000);
    CHECK(status.state == State::interrupted && status.submitted_frames == 4608);
    CHECK(device.received.size() == 4608 * 16);
    CHECK(std::equal(device.received.begin(), device.received.end(), source.wire.begin()));

    // A replacement route accepts only 2.0. A stale 2.1 request cannot
    // silently pick another version or consume the new queue's first frame.
    refill();
    device.wait_error = 0;
    device.subtype = 0x10c;
    CHECK(session.start(L"new", source.queue, settings, mat_2_1).state == State::unsupported_format);
    const auto drain = [&](Output::Status run) {
        CHECK(run.state == State::running && !run.hresult && !run.clock_position);
        while (run.state == State::running) run = session.pump(1000);
        CHECK(run.state == State::drained && run.submitted_frames == 11520);
        CHECK(run.clock_position == run.submitted_frames * 3 && device.received == source.wire);
    };
    drain(session.start(L"new", source.queue, settings, mat_2_0));
    refill();
    device.subtype = 0x30c;
    drain(session.start(L"id", source.queue, settings, mat_2_1));
    refill();
    device.subtype = 0x0c;
    drain(session.start(L"legacy", source.queue, settings));
    refill();
    drain(session.start(L"legacy", source.queue, settings, mat_1_0));

    Source ddp;
    ddp.push(eac3_fixture::mono_frame(6, false, false).bytes);
    ddp.finish();
    const auto opens = device.opens;
    CHECK(session.start(L"id", ddp.queue, mono, mat_2_0).state == State::unsupported_format);
    CHECK(session.start(L"id", ddp.queue, mono, ddplus_atmos).state == State::unsupported_format);
    CHECK(device.opens == opens);
    ooa_transport_period first{};
    CHECK(ddp.api.peek_output(ddp.queue, &first) == OOA_TRANSPORT_OK && !first.first_carrier_frame);
}

void ddplus_programmes() {
    using enum Output::Subformat;
    using eac3_fixture::five_channel_frame;
    constexpr Output::Settings settings{48000, 0x37};
    constexpr auto pair = OOA_TRANSPORT_EAC3_TYPE_A | OOA_TRANSPORT_EAC3_JOC_AUX;
    // Identical carrier, Pc/Pd, rate and 5.0 layout across both changes.
    // The first AU lacks the declaration, the last lacks the payloads.
    Source source;
    source.push(five_channel_frame(false, true));
    for (unsigned sequence = 1; sequence <= 3; ++sequence) {
        auto au = five_channel_frame(true, true, sequence);
        if (sequence == 2)
            for (std::size_t i = 0; i < au.size(); i += 2) std::swap(au[i], au[i + 1]);
        source.push(au);
    }
    source.push(five_channel_frame(true, false));
    source.finish();
    const auto head = [&](unsigned index, unsigned flags) {
        ooa_transport_period_info info{};
        CHECK(source.api.peek_output_info(source.queue, &info) == OOA_TRANSPORT_OK);
        CHECK(info.period.first_carrier_frame == 6144 * index && info.period.source_channels == 5);
        CHECK(info.flags == flags && info.period.pc == 21 && info.period.pd == 128);
    };
    struct Route : Endpoint {
        int start_error{};
        int start() { return start_error ? start_error : Endpoint::start(); }
    } device;
    Session session(device);
    device.frames = 6144;
    CHECK(session.start(L"id", source.queue, settings, ddplus_atmos).state == State::unsupported_format);
    CHECK(!device.opens);
    head(0, 0);
    CHECK(session.start(L"id", source.queue, settings, ddplus).state == State::running);
    auto s = session.pump(1000);
    CHECK(s.state == State::discontinuity && !s.trailing_frames && s.submitted_frames == 6144);
    CHECK(s.clock_position == 6144 * 3 && ooa::iec::word(device.descriptor, 24) == 0x0a);
    Bytes joined = device.received;
    head(1, pair);

    CHECK(session.resume_programme(L"id", source.queue, settings, ddplus).state == State::unsupported_format);
    CHECK(session.probe(L"id", source.queue, settings, ddplus_atmos).result == Output::Probe::Result::supported);
    const auto expected = device.descriptor;
    CHECK(ooa::iec::word(expected, 24) == 0x10a && ooa::iec::word(expected, 28) == 0x0cea);
    CHECK(ooa::iec::word(expected, 20) == 0x37 && ooa::iec::word(expected, 44) == 5);
    const auto resume = [&] { return session.resume_programme(L"new", source.queue, settings, ddplus_atmos); };
    device.open_error = Endpoint::unsupported;
    CHECK(resume().state == State::unsupported_format);
    device.open_error = 0;
    device.get_error = Endpoint::disconnected;
    CHECK(resume().state == State::interrupted);
    head(1, pair);

    // Lose Start after preloading all three JOC periods. The live head
    // now belongs to ordinary DD+. A smaller retry must keep the JOC GUID.
    device.get_error = 0;
    device.frames = 18432;
    device.start_error = Endpoint::disconnected;
    s = resume();
    CHECK(s.state == State::interrupted && session.can_retry_start() && s.submitted_frames == 18432);
    head(4, OOA_TRANSPORT_EAC3_TYPE_A);
    device.start_error = 0;
    device.frames = 4608;
    s = session.retry_start(L"replacement", source.queue);
    CHECK(s.state == State::running && device.descriptor == expected);
    while (s.state == State::running) s = session.pump(1000);
    CHECK(s.state == State::discontinuity && !s.trailing_frames && s.submitted_frames == 18432);
    CHECK(s.clock_position == 18432 * 3 && s.clock_frequency == 192000 * 3);
    joined.insert(joined.end(), device.received.begin(), device.received.end());
    head(4, OOA_TRANSPORT_EAC3_TYPE_A);
    const auto opens = device.opens;
    CHECK(resume().state == State::unsupported_format && device.opens == opens);
    device.frames = 2048;
    s = session.resume_programme(L"plain", source.queue, settings);
    while (s.state == State::running) s = session.pump(1000);
    CHECK(s.state == State::drained && s.submitted_frames == 6144 && s.clock_position == 6144 * 3);
    CHECK(ooa::iec::word(device.descriptor, 24) == 0x0a);
    joined.insert(joined.end(), device.received.begin(), device.received.end());
    CHECK(joined.size() == 122880 && joined == source.wire);

    // Standard DD+ remains a continuous stream regardless of declarations.
    Source ordinary;
    ordinary.push(five_channel_frame(false, false));
    ordinary.push(five_channel_frame(true, true));
    ordinary.push(five_channel_frame(true, false));
    deliver(ordinary, settings, 4608);
}

void ddplus_boundaries() {
    using enum Output::Subformat;
    using eac3_fixture::five_channel_frame;
    for (unsigned buffer : {4096u, 8192u}) {
        Source source;
        source.push(five_channel_frame(true, true, 1, 1));
        source.push(five_channel_frame(false, false, 1, 1));
        source.finish();
        Endpoint device;
        Session session(device);
        device.frames = buffer;
        constexpr Output::Settings settings{44100, 0x37};
        auto s = session.start(L"id", source.queue, settings, ddplus_atmos);
        if (s.state == State::running) s = session.pump(1000);
        CHECK(s.state == State::discontinuity && s.carrier_rate_hz == 176400);
        CHECK(s.submitted_frames + s.trailing_frames == 6144 && s.clock_position == s.submitted_frames * 3);
        ooa_transport_period_info next{};
        CHECK(source.api.peek_output_info(source.queue, &next) == OOA_TRANSPORT_OK);
        CHECK(next.period.first_carrier_frame == 6144 && !next.flags);
        if (buffer == 4096) {
            CHECK(!session.can_retry_start() && s.trailing_frames == 2048);
            CHECK(session.resume_programme(L"id", source.queue, settings).state == State::invalid_source);
        } else {
            CHECK(session.can_retry_start() && !s.submitted_frames && !device.starts);
            device.frames = 2048;
            s = session.retry_start(L"replacement", source.queue);
            CHECK(s.state == State::running && ooa::iec::word(device.descriptor, 24) == 0x10a);
            while (s.state == State::running) s = session.pump(1000);
            CHECK(s.state == State::discontinuity && !s.trailing_frames && s.submitted_frames == 6144);
        }
        CHECK(device.received.size() == 4 * s.submitted_frames);
        CHECK(std::equal(device.received.begin(), device.received.end(), source.wire.begin()));
    }
}

void ddplus_speaker_changes() {
    using enum Output::Subformat;
    using eac3_fixture::seven_channel_frame;
    constexpr Output::Settings rear{48000, 0x637}, height{48000, 0x5037}, height_side{48000, 0x5607};
    for (const auto format : {ddplus, ddplus_atmos}) {
        const bool paired = format == ddplus_atmos;
        for (unsigned frames : {6144u, 12288u}) {
            Source source;
            source.push(seven_channel_frame(false, paired, 1));
            source.push(seven_channel_frame(true, paired, 2));
            source.finish();
            const auto head = [&](unsigned position, unsigned locations) {
                ooa_transport_period_info info{};
                CHECK(source.api.peek_output_info(source.queue, &info) == OOA_TRANSPORT_OK);
                CHECK(info.period.first_carrier_frame == position && info.eac3_channel_map == locations);
                CHECK(info.period.source_channels == 7 && info.period.pd == 256 && info.flags == (paired ? 3u : 0u));
            };
            Endpoint device;
            device.frames = frames;
            Session session(device);
            CHECK(session.probe(L"id", source.queue, height, format).result == Output::Probe::Result::invalid_request);
            CHECK(session.start(L"id", source.queue, height, format).state == State::unsupported_format);
            CHECK(!device.opens);
            head(0, 0xfa00);
            auto s = session.start(L"id", source.queue, rear, format);
            if (frames > 6144) {
                // Prefill stops before the new layout. The saved packet
                // still has rear channels when the live head has heights.
                CHECK(s.state == State::discontinuity && s.trailing_frames == 6144 && !s.submitted_frames);
                CHECK(session.can_retry_start() && device.received.empty());
                head(6144, 0xf810);
                device.frames = 3072;
                s = session.retry_start(L"new", source.queue);
            }
            CHECK(s.state == State::running && ooa::iec::word(device.descriptor, 20) == rear.speaker_mask);
            while (s.state == State::running) s = session.pump(1000);
            CHECK(s.state == State::discontinuity && !s.trailing_frames && s.submitted_frames == 6144);
            CHECK(s.clock_position == 6144 * 3);
            Bytes joined = device.received;
            CHECK(session.resume_programme(L"id", source.queue, rear, format).state == State::unsupported_format);
            head(6144, 0xf810);
            const auto next = frames > 6144 ? height_side : height;
            s = session.resume_programme(L"id", source.queue, next, format);
            CHECK(s.state == State::running && ooa::iec::word(device.descriptor, 20) == next.speaker_mask);
            while (s.state == State::running) s = session.pump(1000);
            CHECK(s.state == State::drained && s.submitted_frames == 6144 && s.clock_position == 6144 * 3);
            joined.insert(joined.end(), device.received.begin(), device.received.end());
            CHECK(joined == source.wire);
        }

        // The two surround positions must use the same convention.
        Source five;
        five.push(eac3_fixture::five_channel_frame(paired, paired));
        Endpoint device;
        Session session(device);
        CHECK(session.start(L"id", five.queue, {48000, 0x417}, format).state == State::unsupported_format);
        CHECK(session.start(L"id", five.queue, {48000, 0x607}, format).state == State::running);
        CHECK(session.stop().state == State::stopped);
    }
}

void negotiation_and_restart() {
    Endpoint device;
    Session session(device);
    Source source;
    source.push(eac3_fixture::ac3_mono());
    device.aligned = 224; // Driver alignment uses nearest 100 ns (46666 + 2/3 ticks).
    auto status = session.start(L"id", source.queue, {48000, 4, 0, 128});
    CHECK(status.state == State::running && device.reactivations == 1);
    CHECK(device.periods == std::vector<std::int64_t>({40000, 46667}));
    CHECK(status.buffer_frames == 512 && status.submitted_frames == 512);
    device.release_error = Endpoint::disconnected;
    device.stop_error = -5;
    status = session.pump(1000);
    CHECK(status.state == State::interrupted && status.hresult == Endpoint::disconnected);
    CHECK(status.submitted_frames == 512 && device.stops == 1 && !device.active);
    CHECK(session.pump(1000).state == State::interrupted && device.gets == 2);

    CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
    source.push(eac3_fixture::ac3_mono());
    source.finish();
    device.release_error = device.stop_error = 0;
    status = session.start(L"new route", source.queue, mono);
    CHECK(status.state == State::running && !status.hresult && !status.clock_position);
    CHECK(device.opens == 2 && device.id == L"new route" && device.starts == 2);
    CHECK(session.stop().state == State::stopped && device.stops == 2);
}

void first_buffer_loss() {
    // Lose the endpoint before its first writable buffer. Retry the same
    // programme on a replacement without resetting the transport clock.
    for (bool resume : {false, true}) {
        for (unsigned frames : {256u, 1024u}) { // Inside one period or spanning two.
            Source source(OOA_TRANSPORT_DTS_CORE);
            if (resume) source.push(dts_fixture::core(384, true));
            source.push(dts_fixture::core());
            source.push(dts_fixture::core(384, false, 16, 13, false, {32, 0}));
            source.finish();
            Endpoint device;
            Session session(device);
            if (resume) {
                CHECK(session.start(L"5.1", source.queue, {48000, 0x60f}).state == State::running);
                CHECK(session.pump(1000).state == State::discontinuity);
            }
            const auto run = [&](const wchar_t* id) {
                return resume ? session.resume_programme(id, source.queue, stereo)
                              : session.start(id, source.queue, stereo);
            };
            const auto origin = resume ? 512u : 0u;
            device.frames = frames;
            for (const auto fault : {Endpoint::disconnected, Endpoint::buffer_error}) {
                device.get_error = fault;
                const auto lost = run(L"lost");
                CHECK(lost.state == Endpoint::failure(fault) && lost.hresult == fault);
                CHECK(!lost.submitted_frames && device.received.empty());
                ooa_transport_period head{};
                CHECK(source.api.peek_output(source.queue, &head) == OOA_TRANSPORT_OK);
                CHECK(head.first_carrier_frame == origin);
            }
            device.get_error = 0;
            device.frames = 512;
            auto status = run(L"replacement");
            while (status.state == State::running) status = session.pump(1000);
            CHECK(status.state == State::drained && status.submitted_frames == 1536);
            CHECK(std::equal(device.received.begin(), device.received.end(),
                             source.wire.begin() + 4 * origin, source.wire.end()));
        }
    }
}

void prefill_retry() {
    struct Route : Endpoint {
        int start_error{};
        int start() { return start_error ? start_error : Endpoint::start(); }
    };
    // Two stereo DD+ periods between mono programmes. Retain the first
    // unplayed packet across device changes, including a second failure
    // with a smaller packet or one reaching into the next IEC period.
    for (const auto second : {1536u, 12288u}) {
        Source source, other;
        std::array<std::optional<std::uint8_t>, 5> blocks{};
        for (unsigned mode : {1u, 2u, 2u, 1u}) {
            blocks[1] = static_cast<std::uint8_t>(source.wire.size() / 24576);
            source.push(eac3_fixture::channel_frame(mode, false, 2048, false, {}, {}, {.later_dynrng = blocks}));
        }
        source.finish();
        Route device;
        device.frames = 6144;
        Session session(device);
        CHECK(session.start(L"mono", source.queue, mono).state == State::running);
        CHECK(session.pump(1000).state == State::discontinuity);
        Bytes joined = device.received;

        device.frames = 4096;
        device.release_error = Endpoint::disconnected;
        auto status = session.resume_programme(L"first", source.queue, {48000, 3, 0, 4096, 12288});
        CHECK(status.state == State::interrupted && !status.submitted_frames);
        CHECK(device.received.empty() && device.starts == 1 && session.can_retry_start());
        CHECK(session.retry_start(L"wrong", other.queue).state == State::invalid_source);
        device.release_error = 0;
        device.frames = second;
        device.start_error = Endpoint::disconnected;
        status = session.retry_start(L"second", source.queue);
        CHECK(status.state == State::interrupted && status.submitted_frames == second);
        CHECK(device.starts == 1 && device.received.size() == second * 4);
        CHECK(std::equal(device.received.begin(), device.received.end(), source.wire.begin() + 24576));
        device.start_error = 0;

        device.get_error = Endpoint::buffer_error;
        device.frames = 3072;
        CHECK(session.retry_start(L"lost", source.queue).hresult == Endpoint::buffer_error);
        ooa_transport_period head{};
        CHECK(source.api.peek_output(source.queue, &head) == OOA_TRANSPORT_OK);
        CHECK(head.first_carrier_frame == 6144 + std::max(second, 4096u));
        device.get_error = 0;
        CHECK(session.retry_start(L"ready", source.queue).state == State::running);
        CHECK(!session.can_retry_start());
        CHECK(session.retry_start(L"busy", source.queue).state == State::busy);
        do status = session.pump(1000); while (status.state == State::running);
        CHECK(status.state == State::discontinuity && status.submitted_frames == 12288);
        CHECK(!status.trailing_frames && status.clock_position == 3 * 12288);
        joined.insert(joined.end(), device.received.begin(), device.received.end());
        CHECK(session.retry_start(L"played", source.queue).state == State::invalid_source);
        CHECK(session.resume_programme(L"mono", source.queue, mono).state == State::running);
        CHECK(session.pump(1000).state == State::running);
        CHECK(session.pump(1000).state == State::drained);
        joined.insert(joined.end(), device.received.begin(), device.received.end());
        CHECK(joined == source.wire && device.starts == 3 && device.stops == 3);
    }
}

void short_prefill_retry() {
    // The failed packet ends inside a MAT period. A larger endpoint
    // consumes the suffix but needs more data than the queue can supply.
    for (bool complete : {false, true}) {
        Source source(OOA_TRANSPORT_TRUEHD_MAT);
        for (const auto& unit : hdmi_fixture::mat_units()) source.push(unit);
        if (complete) source.finish();
        const auto published = static_cast<unsigned>(source.wire.size() / 16);
        Endpoint device;
        device.frames = 2304;
        device.release_error = Endpoint::disconnected;
        Session session(device);
        const auto lost = session.start(L"mat", source.queue, stereo, Output::Subformat::mat_2_1);
        CHECK(lost.state == State::interrupted && session.can_retry_start());
        const auto descriptor = device.descriptor;
        device.release_error = 0;
        device.frames = published + 384;
        const auto short_run = session.retry_start(L"large", source.queue);
        CHECK(short_run.state == (complete ? State::incomplete_packet : State::underrun));
        CHECK(short_run.trailing_frames == published && !short_run.submitted_frames);
        CHECK(session.can_retry_start() && !device.starts && device.received.empty());
        // A full retained prefix also works with an empty transport queue.
        device.frames = 3840;
        auto status = session.retry_start(L"aligned", source.queue);
        CHECK(status.state == State::running && device.descriptor == descriptor);
        if (!complete) source.finish();
        while (status.state == State::running) status = session.pump(1000);
        CHECK(status.state == State::drained && device.received == source.wire);
        CHECK(!session.can_retry_start() && device.starts == 1 && device.stops == 1);
    }

    // Explicit cancellation releases the borrowed queue and its prefix.
    Source source;
    source.push(eac3_fixture::ac3_mono());
    Endpoint device;
    device.frames = 2048;
    Session session(device);
    CHECK(session.start(L"large", source.queue, mono).state == State::underrun);
    CHECK(session.can_retry_start());
    CHECK(session.stop().state == State::underrun && !session.can_retry_start());
    CHECK(session.retry_start(L"cancelled", source.queue).state == State::invalid_source);
    CHECK(device.opens == 1 && !device.starts);

    // Once Start succeeds, even an unconsumed suffix of a larger packet
    // must not survive a playback interruption as a fresh programme.
    CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
    source.push(eac3_fixture::ac3_mono());
    CHECK(session.start(L"large", source.queue, mono).state == State::underrun);
    device.frames = 512;
    CHECK(session.retry_start(L"smaller", source.queue).state == State::running);
    device.wait_error = Endpoint::disconnected;
    CHECK(session.pump(1000).state == State::interrupted && !session.can_retry_start());
    CHECK(session.retry_start(L"played", source.queue).state == State::invalid_source);
}

// IAudioClient::Initialize rounds a fractional buffer up to a whole frame.
struct WholeFrames : Endpoint {
    int initialize(std::int64_t period) {
        const auto hz = ooa::iec::word(descriptor, 4) | (ooa::iec::word(descriptor, 6) << 16);
        frames = static_cast<unsigned>((period * hz + 9'999'999) / 10'000'000);
        return Endpoint::initialize(period);
    }
};

void retry_packet_size() {
    using enum Output::Subformat;
    using Result = Output::Probe::Result;
    // Reopening with the same duration repeats a short prefill.
    const auto run = [](Source& source, Output::Settings settings, Output::Subformat format,
                        unsigned prefix, unsigned request, unsigned actual, Output::Settings next = {}) {
        source.finish();
        WholeFrames device;
        Session session(device);
        Source other;
        const auto short_state = next.content_rate_hz ? State::discontinuity : State::incomplete_packet;
        auto status = session.start(L"id", source.queue, settings, format);
        CHECK(status.state == short_state && status.buffer_frames == settings.requested_frames);
        CHECK(status.trailing_frames == prefix && !status.submitted_frames && session.can_retry_start());
        const auto descriptor = device.descriptor;
        CHECK(session.probe_retry_start(L"id", other.queue).result == Result::invalid_source);
        CHECK(session.retry_start_with_frames(L"id", other.queue, request).state == State::invalid_source);
        CHECK(session.probe(L"id", source.queue, settings, format).result == Result::invalid_source);
        CHECK(device.opens == 1);

        // The queue holds a different programme or is empty. Probe the
        // retained descriptor without claiming a buffer or losing the prefix.
        device.open_error = Endpoint::unsupported;
        CHECK(session.probe_retry_start(L"other", source.queue).result == Result::unsupported);
        device.open_error = 0;
        const auto probe = session.probe_retry_start(L"id", source.queue);
        CHECK(probe.result == Result::supported && probe.minimum_period_100ns == 40000);
        CHECK(device.opens == 3 && device.descriptor == descriptor && session.can_retry_start());
        CHECK(device.periods.size() == 1 && device.gets == 1 && !device.starts);
        CHECK(session.pump(1000).state == short_state);

        // A second oversized attempt must leave the initial request intact.
        const auto larger = settings.requested_frames + 384;
        status = session.retry_start_with_frames(L"id", source.queue, larger);
        CHECK(status.state == short_state && status.buffer_frames == larger && status.trailing_frames == prefix);
        status = session.retry_start(L"id", source.queue);
        CHECK(status.state == short_state && status.buffer_frames == settings.requested_frames);
        CHECK(!device.starts && session.can_retry_start());
        status = session.retry_start_with_frames(L"id", source.queue, request);
        CHECK(status.state == State::running && status.buffer_frames == actual && device.descriptor == descriptor);
        CHECK(session.probe_retry_start(L"id", source.queue).result == Result::busy);
        CHECK(session.retry_start_with_frames(L"id", source.queue, 0).state == State::busy);
        while (status.state == State::running) status = session.pump(1000);
        CHECK(status.state == (next.content_rate_hz ? State::discontinuity : State::drained));
        CHECK(status.submitted_frames == prefix && !status.trailing_frames && status.clock_position == 3 * prefix);
        CHECK(session.probe_retry_start(L"id", source.queue).result == Result::invalid_source);
        CHECK(session.retry_start_with_frames(L"id", source.queue, 0).state == State::invalid_source);
        Bytes joined = device.received;
        if (next.content_rate_hz) {
            status = session.resume_programme(L"id", source.queue, next, format);
            CHECK(status.state == State::running && ooa::iec::word(device.descriptor, 20) == next.speaker_mask);
            while (status.state == State::running) status = session.pump(1000);
            CHECK(status.state == State::drained && status.submitted_frames == next.total_frames);
            joined.insert(joined.end(), device.received.begin(), device.received.end());
        }
        CHECK(joined == source.wire);
    };

    Source ddp;
    ddp.push(eac3_fixture::seven_channel_frame(false, true, 1));
    ddp.push(eac3_fixture::seven_channel_frame(true, true, 2));
    run(ddp, {48000, 0x637, 0, 12288}, ddplus_atmos, 6144, 1, 768, {48000, 0x5037, 0, 0, 6144});

    Source core(OOA_TRANSPORT_DTS_CORE);
    core.push(dts_fixture::core());
    core.push(dts_fixture::core(384, false, 16, 13, false, {32, 0}));
    core.push(dts_fixture::core(384, true));
    run(core, {48000, 3, 0, 2048}, standard, 1536, 768, 768, {48000, 0x60f, 0, 0, 512});

    Source mat(OOA_TRANSPORT_TRUEHD_MAT);
    for (const auto& unit : hdmi_fixture::surround96()) mat.push(unit);
    run(mat, {96000, 0x63f, 0, 15360}, mat_1_0, 11520, 0, 3840);
}

void requested_packet_frames() {
    // Rounding the initial duration to the nearest tick would request
    // slightly more than one DTS period, allocating 513 frames.
    WholeFrames device;
    Session session(device);
    for (const auto rate : {44100u, 48000u}) {
        Source source(OOA_TRANSPORT_DTS_CORE);
        source.push(dts_fixture::core(192, false, 16, rate == 44100 ? 8 : 13));
        source.finish();
        auto status = session.start(L"core", source.queue, {rate, 3, 0, 0, 512});
        CHECK(status.state == State::running && status.buffer_frames == 512);
        CHECK(session.pump(1000).state == State::drained && device.received == source.wire);
    }

    Source ac3;
    ac3.push(eac3_fixture::ac3_mono());
    ac3.finish();
    device.release_error = Endpoint::disconnected;
    CHECK(session.start(L"old", ac3.queue, {48000, 4, 0, 0, 1536}).state == State::interrupted);
    device.release_error = 0;
    auto status = session.retry_start_with_frames(L"new", ac3.queue, 512);
    CHECK(status.state == State::running && status.buffer_frames == 512);
    while (status.state == State::running) status = session.pump(1000);
    CHECK(status.state == State::drained && device.received == ac3.wire);
}

void fractional_programme_end() {
    using enum Output::Subformat;
    // At 176.4 kHz a 6144-frame DD+ period ends between ticks 348299
    // and 348300. Observe the latter on a poll, at wakeup or on a retry.
    enum Reading { poll, wakeup, retry };
    struct Switching : Endpoint {
        Reading reading{};
        int connect(std::uint64_t& frequency) {
            const auto hr = Endpoint::connect(frequency);
            frequency = 10000000;
            return hr;
        }
        int wait(unsigned timeout) {
            const auto hr = Endpoint::wait(timeout);
            ticks = reading == wakeup ? 348300 : 348299;
            imprecise = reading == retry;
            return hr;
        }
        int position(std::uint64_t& value, std::uint64_t& stamp) {
            const auto hr = Endpoint::position(value, stamp);
            if (hr == 1) ++ticks;
            return hr;
        }
        void wait_for_clock() { ++polls; ++ticks; }
    };
    for (const auto reading : {poll, wakeup, retry}) {
        Source source;
        source.push(eac3_fixture::five_channel_frame(true, true, 1, 1));
        source.push(eac3_fixture::five_channel_frame(false, false, 1, 1));
        source.finish();
        Switching device;
        device.frames = 6144;
        device.reading = reading;
        Session session(device);
        constexpr Output::Settings settings{44100, 0x37, 0, 0, 6144};
        CHECK(session.start(L"A", source.queue, settings, ddplus_atmos).state == State::running);
        const auto first = session.pump(1000);
        CHECK(first.state == State::discontinuity && !first.hresult && !first.trailing_frames);
        CHECK(first.submitted_frames == 6144 && first.clock_position == 348300 && device.polls == (reading == poll));
        auto joined = device.received;
        CHECK(session.probe(L"B", source.queue, settings, ddplus).result == Output::Probe::Result::supported);
        CHECK(session.resume_programme(L"B", source.queue, settings, ddplus).state == State::running);
        CHECK(ooa::iec::word(device.descriptor, 24) == 0x0a);
        CHECK(session.pump(1000).state == State::drained);
        joined.insert(joined.end(), device.received.begin(), device.received.end());
        CHECK(joined == source.wire);
    }
}

void programme_switch() {
    // The first two stereo periods change type (I to II). A 5.1 period
    // starts at frame 1536 on the same two-word 48 kHz carrier.
    const auto surround = dts_fixture::core(384, true);
    for (unsigned frames : {768u, 1024u, 2048u}) {
        Source source(OOA_TRANSPORT_DTS_CORE);
        source.push(dts_fixture::core());
        source.push(dts_fixture::core(384, false, 16, 13, false, {32, 0}));
        source.push(surround);
        source.finish();
        Endpoint device;
        device.frames = frames;
        Session session(device);
        auto status = session.start(L"stereo", source.queue, stereo);
        while (status.state == State::running) status = session.pump(1000);
        CHECK(status.state == State::discontinuity && !status.hresult);
        CHECK(status.submitted_frames == 1536 / frames * frames);
        CHECK(status.trailing_frames == 1536 % frames);
        CHECK(status.clock_position == status.submitted_frames * 3);
        CHECK(device.received.size() == status.submitted_frames * 4);
        CHECK(std::equal(device.received.begin(), device.received.end(), source.wire.begin()));
        CHECK(device.starts == (frames <= 1536) && device.stops == device.starts);
        ooa_transport_period next{};
        CHECK(source.api.peek_output(source.queue, &next) == OOA_TRANSPORT_OK);
        CHECK(next.first_carrier_frame == 1536 && next.source_channels == 6);

        CHECK(session.can_retry_start() == (frames > 1536));
        if (session.can_retry_start()) {
            device.frames = 768;
            status = session.retry_start(L"smaller", source.queue);
            while (status.state == State::running) status = session.pump(1000);
            CHECK(status.state == State::discontinuity && !status.trailing_frames);
            CHECK(device.received.size() == 1536 * 4);
            CHECK(std::equal(device.received.begin(), device.received.end(), source.wire.begin()));
        }
        const auto prefix = device.received;
        device.frames = 512;
        constexpr Output::Settings replacement{48000, 0x60f, 0, 0, 512};
        if (!status.trailing_frames) {
            // An ordinary start still requires frame zero. Neither a
            // mismatched programme nor a failing route consumes the head.
            CHECK(session.start(L"surround", source.queue, replacement).state == State::invalid_source);
            CHECK(session.resume_programme(L"surround", source.queue, stereo).state == State::unsupported_format);
            device.open_error = Endpoint::unsupported;
            CHECK(session.resume_programme(L"old", source.queue, replacement).state == State::unsupported_format);
            device.open_error = 0;
            CHECK(source.api.peek_output(source.queue, &next) == OOA_TRANSPORT_OK && next.first_carrier_frame == 1536);
            status = session.resume_programme(L"surround", source.queue, replacement);
        } else {
            CHECK(session.probe(L"surround", source.queue, replacement).result == Output::Probe::Result::invalid_source);
            CHECK(session.resume_programme(L"surround", source.queue, replacement).state == State::invalid_source);
            CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
            source.wire.clear();
            source.push(surround);
            source.finish();
            status = session.start(L"surround", source.queue, replacement);
        }
        CHECK(status.state == State::running && ooa::iec::word(device.descriptor, 44) == 6);
        CHECK(!status.clock_position && status.submitted_frames == 512);
        CHECK(session.pump(1000).state == State::drained);
        CHECK(std::equal(device.received.begin(), device.received.end(),
                         source.wire.begin() + (frames == 1024 ? 0 : prefix.size()), source.wire.end()));
    }
}

void programme_chain() {
    // Three independently configured DD+ programmes share a 192 kHz queue.
    // Device clocks restart twice while the transport clock keeps advancing.
    Source source;
    std::array<std::optional<std::uint8_t>, 5> blocks{};
    for (unsigned mode : {1u, 2u, 1u})
        source.push(eac3_fixture::channel_frame(mode, false, 2048, false, {}, {}, {.later_dynrng = blocks}));
    source.finish();
    struct SwitchingEndpoint : Endpoint {
        std::uint64_t frequency{};
        int connect(std::uint64_t& value) {
            const auto hr = Endpoint::connect(value);
            value = frequency;
            return hr;
        }
        int wait(unsigned timeout) {
            const auto hr = Endpoint::wait(timeout);
            // The event precedes the last submitted frame's end by one tick.
            ticks = (received.size() / stride) * frequency / 192000 - 1;
            return hr;
        }
        void wait_for_clock() { ++polls; ++ticks; }
    } device;
    Session session(device);
    Bytes joined;
    constexpr std::uint64_t clocks[]{192000, 10000000, 768000}; // Frames, 100 ns, bytes.
    constexpr auto endpoints = std::array{L"A", L"B", L"C"};
    for (unsigned i = 0; i < 3; ++i) {
        device.frames = 1536u << i;
        device.frequency = clocks[i];
        auto settings = i == 1 ? stereo : mono;
        settings.requested_frames = device.frames;
        settings.total_frames = 6144;
        if (i) {
            device.open_error = Endpoint::unsupported;
            CHECK(session.probe(L"rejected", source.queue, settings).result == Output::Probe::Result::unsupported);
            device.open_error = 0;
        }
        const auto probe = session.probe(endpoints[i], source.queue, settings);
        CHECK(probe.result == Output::Probe::Result::supported && probe.minimum_period_100ns == 40000);
        CHECK(device.periods.size() == i && device.starts == i && device.stops == i);
        const auto descriptor = device.descriptor;
        CHECK(ooa::iec::word(descriptor, 44) == (i == 1 ? 2 : 1));
        ooa_transport_period head{};
        CHECK(source.api.peek_output(source.queue, &head) == OOA_TRANSPORT_OK && head.first_carrier_frame == 6144 * i);
        auto status = i ? session.resume_programme(endpoints[i], source.queue, settings)
                        : session.start(endpoints[i], source.queue, settings);
        CHECK(device.descriptor == descriptor && device.id == endpoints[i]);
        CHECK(status.state == State::running && status.carrier_rate_hz == 192000);
        CHECK(status.clock_frequency == clocks[i] && !status.clock_position && !status.qpc_100ns);
        CHECK(session.resume_programme(L"other", source.queue, mono).state == State::busy);
        while (status.state == State::running) status = session.pump(1000);
        CHECK(status.state == (i == 2 ? State::drained : State::discontinuity));
        CHECK(status.submitted_frames == 6144 && !status.trailing_frames);
        CHECK(device.polls == i + 1 && status.clock_position == 32 * clocks[i] / 1000);
        joined.insert(joined.end(), device.received.begin(), device.received.end());
    }
    CHECK(joined == source.wire && device.starts == 3 && device.stops == 3);
    CHECK(session.resume_programme(L"C", source.queue, mono).state == State::invalid_source);
}

void programme_length() {
    // End the same 32 ms programme at EOF or at the first stereo period.
    constexpr unsigned frames = 6144;
    std::array<std::optional<std::uint8_t>, 5> blocks{};
    const auto first = eac3_fixture::channel_frame(1, false, 2048, false, {}, {}, {.later_dynrng = blocks});
    const auto next = eac3_fixture::channel_frame(2, false, 2048, false, {}, {}, {.later_dynrng = blocks});
    struct Run { unsigned buffer, total; };
    for (bool change : {false, true}) {
        for (const auto [buffer, total] : {Run{1536, 0}, Run{1536, frames}, Run{1536, 2 * frames},
                                           Run{4096, 2 * frames}, Run{2 * frames, 2 * frames}}) {
            Source source;
            source.push(first);
            if (change) source.push(next);
            source.finish();
            Endpoint device;
            device.frames = buffer;
            Session session(device);
            auto status = session.start(L"mono", source.queue, {48000, 4, 0, buffer, total});
            while (status.state == State::running) status = session.pump(1000);
            const bool mismatch = total && total != frames;
            const auto expected = change ? State::discontinuity : State::drained;
            CHECK(status.state == (mismatch ? State::invalid_source : expected));
            CHECK(!status.hresult && status.submitted_frames == frames / buffer * buffer);
            CHECK(status.trailing_frames == frames % buffer);
            if (!mismatch) CHECK(status.clock_position == 3 * frames);
            CHECK(device.received.size() == status.submitted_frames * 4);
            CHECK(std::equal(device.received.begin(), device.received.end(), source.wire.begin()));
            if (!change) continue;
            ooa_transport_period head{};
            if (mismatch) {
                CHECK(session.probe(L"stereo", source.queue, stereo).result == Output::Probe::Result::invalid_source);
                CHECK(session.resume_programme(L"stereo", source.queue, stereo).state == State::invalid_source);
                CHECK(device.opens == 1);
            }
            CHECK(source.api.peek_output(source.queue, &head) == OOA_TRANSPORT_OK);
            CHECK(head.first_carrier_frame == frames && head.source_channels == 2);
            if (!mismatch) {
                CHECK(session.probe(L"stereo", source.queue, stereo).result == Output::Probe::Result::supported);
                CHECK(session.resume_programme(L"stereo", source.queue, stereo).state == State::running);
            }
        }
    }
}

void programme_boundary_ownership() {
    // The next 1024-frame period changes from stereo to 5.1 at frame 512.
    const auto next = dts_fixture::core(768, true, 16, 13, true, {32, 0});
    constexpr Output::Settings surround{48000, 0x60f};
    Source source(OOA_TRANSPORT_DTS_CORE);
    const auto preload = [&](Source& s) {
        s.push(dts_fixture::core());
        s.push(next);
        s.finish();
    };
    Endpoint device;
    Session session(device);
    const auto run = [&] {
        preload(source);
        CHECK(session.start(L"A", source.queue, stereo).state == State::running);
        return session.pump(1000);
    };
    CHECK(run().state == State::discontinuity);
    // A different queue can have identical descriptors and read position.
    Source other(OOA_TRANSPORT_DTS_CORE);
    preload(other);
    std::array<std::uint8_t, 512 * 4> skip{};
    ooa_transport_delivery read{};
    CHECK(other.api.read_output(other.queue, skip.data(), skip.size(), &read) == OOA_TRANSPORT_OK);
    CHECK(session.probe(L"B", other.queue, surround).result == Output::Probe::Result::invalid_source);
    CHECK(session.resume_programme(L"B", other.queue, surround).state == State::invalid_source);
    CHECK(device.opens == 1);

    // Reset the same handle and read halfway into the matching period.
    // peek_output still reports frame 512 and the full 1024-frame period.
    CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
    source.push(next);
    source.finish();
    CHECK(source.api.read_output(source.queue, skip.data(), skip.size(), &read) == OOA_TRANSPORT_OK);
    CHECK(session.resume_programme(L"B", source.queue, surround).state == State::invalid_source);
    CHECK(device.starts == 1 && device.releases == 1);

    CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
    device.stop_error = Endpoint::disconnected;
    CHECK(run().hresult == Endpoint::disconnected);
    CHECK(session.resume_programme(L"B", source.queue, surround).state == State::invalid_source);
    device.stop_error = 0;
    CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
    CHECK(run().state == State::discontinuity);
    session.stop();
    CHECK(session.probe(L"B", source.queue, surround).result == Output::Probe::Result::invalid_source);
    CHECK(session.resume_programme(L"B", source.queue, surround).state == State::invalid_source);
}

void extension_rate() {
    auto extension = dts_fixture::core();
    extension[10] |= 0x50; // Header advertises X96. The packer leaves its presentation rate unknown.
    for (unsigned rate : {48000u, 96000u}) {
        Source source(OOA_TRANSPORT_DTS_CORE);
        source.push(extension);
        Endpoint device;
        Session session(device);
        CHECK(session.start(L"id", source.queue, {rate, 3}).state == State::running);
        source.push(extension);
        source.push(dts_fixture::core());
        source.finish();
        CHECK(session.pump(1000).state == State::running);
        if (rate == 48000) {
            CHECK(session.pump(1000).state == State::running);
            CHECK(session.pump(1000).state == State::drained && device.received == source.wire);
        } else {
            CHECK(session.pump(1000).state == State::discontinuity && device.releases == 2);
            ooa_transport_period next{};
            CHECK(source.api.peek_output(source.queue, &next) == OOA_TRANSPORT_OK);
            CHECK(next.first_carrier_frame == 1024 && next.source_rate_hz == 48000);
            CHECK(session.resume_programme(L"48k", source.queue, stereo).state == State::running);
            CHECK(session.pump(1000).state == State::drained && device.received.size() == 512 * 4);
            CHECK(std::equal(device.received.begin(), device.received.end(), source.wire.begin() + 1024 * 4));
        }
    }
}

void short_packet() {
    for (unsigned length : {1536u, 0u}) {
        Source source;
        source.push(eac3_fixture::ac3_mono());
        source.finish();
        Endpoint device;
        device.frames = 1024;
        Session session(device);
        auto status = session.start(L"id", source.queue, {48000, 4, 0, 0, length});
        if (!length) {
            CHECK(status.state == State::running);
            status = session.pump(1000);
        }
        CHECK(status.state == State::incomplete_packet && status.trailing_frames == 512);
        CHECK(status.submitted_frames == (length ? 0u : 1024u));
        CHECK(device.gets == (length ? 0u : 1u) && device.gets == device.releases);
        CHECK(device.starts == device.gets && device.polls == device.gets);
        CHECK(std::equal(device.received.begin(), device.received.end(), source.wire.begin()));
        if (length) {
            device.frames = 1536;
            CHECK(session.start(L"id", source.queue, mono).state == State::running);
            CHECK(session.pump(1000).state == State::drained);
            CHECK(device.received == source.wire);
        }
    }
    Source source;
    source.push(eac3_fixture::ac3_mono());
    Endpoint device;
    device.frames = 1024;
    Session session(device);
    CHECK(session.start(L"id", source.queue, mono).state == State::running);
    CHECK(session.pump(1000).state == State::underrun);
    CHECK(device.gets == 1 && device.stops == 1 && !device.polls);

    // A shorter declared length ends inside the first period. Reject the
    // surplus without pulling another packet from that period.
    CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
    source.push(eac3_fixture::ac3_mono());
    source.finish();
    device.frames = 512;
    CHECK(session.start(L"id", source.queue, {48000, 4, 0, 0, 1024}).state == State::running);
    CHECK(session.pump(1000).submitted_frames == 1024);
    CHECK(session.pump(1000).state == State::invalid_source);
    ooa_transport_period next{};
    CHECK(source.api.peek_output(source.queue, &next) == OOA_TRANSPORT_OK);
    CHECK(next.first_carrier_frame == 1024);
}

void buffer_retry() {
    for (bool repeated : {false, true}) {
        Endpoint device;
        device.frames = 1536;
        Session session(device);
        Source source;
        auto unit = eac3_fixture::ac3_mono();
        source.push(unit);
        CHECK(session.start(L"id", source.queue, mono).state == State::running);
        unit[5] |= 1;
        source.push(unit);
        device.get_error = Endpoint::buffer_error;
        const auto deferred = session.pump(1000);
        CHECK(deferred.state == State::running && deferred.submitted_frames == 1536);
        CHECK(device.gets == 2 && device.releases == 1);
        unit[5] |= 2;
        source.push(unit);
        source.finish();
        if (repeated) {
            CHECK(session.pump(1000).hresult == Endpoint::buffer_error);
            CHECK(!device.active && device.gets == 3 && device.releases == 1);
        } else {
            device.get_error = 0;
            CHECK(session.pump(1000).submitted_frames == 3072);
            CHECK(session.pump(1000).submitted_frames == 4608);
            CHECK(session.pump(1000).state == State::drained);
            CHECK(device.received == source.wire && device.releases == 3);
        }
    }
}

void clock_tick_boundary() {
    // The last frame ends strictly between adjacent ticks after 2,822,804
    // 512-frame periods at 44.1 kHz. Its fractional tick is 1/441.
    Output::Status long_run{};
    long_run.carrier_rate_hz = 44100;
    long_run.clock_frequency = 1'000'000'000;
    long_run.submitted_frames = 2'822'804ULL * 512;
    long_run.clock_position = 32'772'690'430'839;
    CHECK(clock_order(long_run) < 0);
    ++long_run.clock_position;
    CHECK(clock_order(long_run) > 0);

    // Give a single packet enough ticks to exercise the rounding boundary
    // that a nanosecond clock reaches only after hours of playback.
    constexpr auto ticks_per_frame = std::uint64_t{1} << 48;
    constexpr auto end = 1536 * ticks_per_frame;
    struct TickEndpoint : Endpoint {
        int drift{};
        int connect(std::uint64_t& frequency) {
            const auto hr = Endpoint::connect(frequency);
            frequency = ticks_per_frame * 48000;
            return hr;
        }
        int wait(unsigned timeout) {
            const auto hr = Endpoint::wait(timeout);
            ticks = drift < 0 ? end - 1 : end + drift;
            return hr;
        }
        void wait_for_clock() { ++polls; ++ticks; }
    };
    for (int drift : {-1, 0, 1}) {
        Source source;
        source.push(eac3_fixture::ac3_mono());
        if (drift > 0) source.push(eac3_fixture::ac3_mono());
        source.finish();
        TickEndpoint device;
        device.frames = 1536;
        device.drift = drift;
        Session session(device);
        CHECK(session.start(L"id", source.queue, mono).state == State::running);
        const auto s = session.pump(1000);
        CHECK(s.state == (drift > 0 ? State::discontinuity : State::drained));
        CHECK(device.polls == (drift < 0) && s.clock_position == end + (drift > 0));
        CHECK(s.submitted_frames == 1536);
    }
}

void clock_overrun() {
    struct AtEnd : Endpoint {
        bool late{};
        int wait(unsigned timeout) {
            const auto hr = Endpoint::wait(timeout);
            ticks += 3 * frames + late; // At the submitted boundary or one device tick past it.
            return hr;
        }
    };
    for (unsigned frames : {512u, 1536u}) {
        Source source;
        const auto preload = [&] {
            source.wire.clear();
            source.push(eac3_fixture::ac3_mono());
            source.push(eac3_fixture::ac3_mono());
            source.finish();
        };
        preload();
        AtEnd device;
        device.frames = frames;
        Session session(device);
        CHECK(session.start(L"id", source.queue, mono).state == State::running);
        device.late = true;
        const auto lost = session.pump(1000);
        CHECK(lost.state == State::discontinuity && lost.clock_position == 3 * frames + 1);
        CHECK(lost.submitted_frames == frames && device.gets == 1 && device.stops == 1);
        // Leave both a partly read IEC period and a fresh one at the first unsent frame.
        ooa_transport_period next{};
        CHECK(source.api.peek_output(source.queue, &next) == OOA_TRANSPORT_OK);
        CHECK(next.first_carrier_frame == frames);
        CHECK(session.probe(L"new", source.queue, mono).result == Output::Probe::Result::invalid_source);

        CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
        preload();
        auto status = session.start(L"reopened", source.queue, mono);
        while (status.state == State::running) {
            device.late = status.submitted_frames == 3072; // A late EOF wakeup is normal.
            status = session.pump(1000);
        }
        CHECK(status.state == State::drained && device.received == source.wire && device.stops == 2);

        // The prepared packet still needs to play even if the queue now reports END.
        CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
        preload();
        CHECK(session.start(L"id", source.queue, mono).state == State::running);
        device.late = false;
        device.get_error = Endpoint::buffer_error;
        CHECK(session.pump(1000).state == State::running);
        const auto gets = device.gets;
        device.get_error = 0;
        device.late = true;
        const auto retry = session.pump(1000);
        CHECK(retry.state == State::discontinuity && retry.submitted_frames == frames);
        CHECK(device.gets == gets && device.stops == 3);
    }
}

struct ManualClock {
    using time_point = std::chrono::steady_clock::time_point;
    static inline time_point time{};
    static time_point now() { return time; }
};

void check_ddplus_resume(auto& session, Endpoint& device, Source& source, const wchar_t* id,
                         State prior, bool eligible) {
    using enum Output::Subformat;
    using Result = Output::Probe::Result;
    constexpr Output::Settings settings{44100, 0x37, 0, 0, 6144};
    Bytes joined = device.received;
    const auto probe = session.probe(id, source.queue, settings, ddplus);
    ooa_transport_period next{};
    CHECK(source.api.peek_output(source.queue, &next) == OOA_TRANSPORT_OK && next.first_carrier_frame == 6144);
    CHECK(session.pump(80).state == prior);
    if (!eligible) {
        CHECK(probe.result == Result::invalid_source);
        CHECK(session.resume_programme(id, source.queue, settings, ddplus).state == State::invalid_source);
        return;
    }
    CHECK(probe.result == Result::supported);
    device.wait_error = device.position_error = 0;
    device.frames = 2048;
    auto resumed = session.resume_programme(id, source.queue, settings, ddplus);
    CHECK(resumed.state == State::running && resumed.clock_frequency == 3 * 176400);
    CHECK(!resumed.clock_position && !resumed.qpc_100ns && ooa::iec::word(device.descriptor, 24) == 0x0a);
    while (resumed.state == State::running) resumed = session.pump(80);
    CHECK(resumed.state == State::drained && resumed.submitted_frames == 6144 && resumed.clock_position == 3 * 6144);
    joined.insert(joined.end(), device.received.begin(), device.received.end());
    CHECK(joined == source.wire);
}

// A missing event and a timeout while draining can both leave a whole
// programme confirmed by Stop. At 176.4 kHz the first DD+ period ends
// between 10 MHz ticks 348299 and 348300.
void frozen_programme_boundary() {
    using namespace std::chrono_literals;
    using enum Output::Subformat;
    using Result = Output::Probe::Result;
    enum Exit { lost_event, wait_failure, drain_timeout, during_stop, after_stop };
    struct Freezing : Endpoint {
        Source* producer{};
        std::uint64_t frozen{};
        bool regress{};
        int connect(std::uint64_t& frequency) {
            const auto hr = Endpoint::connect(frequency);
            if (!starts) frequency = 10'000'000;
            return hr;
        }
        int stop() {
            const auto hr = Endpoint::stop();
            if (stops == 1) {
                ticks = frozen;
                imprecise = regress;
                if (producer) {
                    producer->push(eac3_fixture::five_channel_frame(false, false, 2, 1));
                    producer->finish();
                }
            }
            return hr;
        }
        int position(std::uint64_t& value, std::uint64_t& stamp) {
            const auto hr = Endpoint::position(value, stamp);
            if (hr == 1) --ticks;
            return hr;
        }
        void wait_for_clock() {
            if (stops) return Endpoint::wait_for_clock();
            ++polls;
            ManualClock::time += 80ms;
            ticks = 348299;
        }
    };
    constexpr Output::Settings settings{44100, 0x37, 0, 0, 6144};
    // A precision retry from 348301 to 348300 regresses even though
    // both positions cover the full programme.
    struct Reading { unsigned tick; bool regress; };
    for (auto reason : {lost_event, wait_failure, drain_timeout, after_stop, during_stop}) {
        for (auto [frozen, regress] : {Reading{348299, false}, Reading{348300, false}, Reading{348301, true}}) {
            Source source;
            source.push(eac3_fixture::five_channel_frame(true, true, 1, 1));
            Freezing device;
            device.frames = 6144;
            device.frozen = frozen;
            device.regress = regress;
            if (reason == during_stop) device.producer = &source;
            else if (reason != after_stop) {
                source.push(eac3_fixture::five_channel_frame(false, false, 2, 1));
                source.finish();
            }
            if (reason == lost_event) device.wait_error = Endpoint::timed_out;
            if (reason == wait_failure) device.wait_error = Endpoint::wait_failed;
            Session<Freezing, ManualClock> session(device);
            auto initial = settings;
            if (reason == after_stop) initial.total_frames = 0;
            CHECK(session.start(L"id", source.queue, initial, ddplus_atmos).state == State::running);
            const auto old = session.pump(80);
            // With a declared end, the clock poll reaches the deadline
            // before the producer publishes during Stop.
            const auto expected = reason == after_stop ? State::underrun : State::timeout;
            CHECK(old.state == (reason == wait_failure ? State::unavailable : expected));
            CHECK(old.hresult == device.wait_error && old.clock_position == frozen);
            CHECK(old.submitted_frames == 6144 && !old.trailing_frames && device.stops == 1);
            if (reason == after_stop) {
                CHECK(session.probe(L"id", source.queue, settings, ddplus).result == Result::invalid_source);
                source.push(eac3_fixture::five_channel_frame(false, false, 2, 1));
                source.finish();
            }
            check_ddplus_resume(session, device, source, L"id", old.state, frozen >= 348300 && !regress);
        }
    }

    // The clock covers the submitted packet in every case. A deferred
    // GetBuffer or a split prefill can leave the next programme visible
    // while an entire old period still awaits submission.
    enum Pending { same_programme, wrong_length, deferred, split_prefill };
    for (auto pending : {same_programme, wrong_length, deferred, split_prefill}) {
        Source source;
        source.push(eac3_fixture::five_channel_frame(true, true, 1, 1));
        if (pending != wrong_length) source.push(eac3_fixture::five_channel_frame(true, true, 2, 1));
        source.push(eac3_fixture::five_channel_frame(false, false, 3, 1));
        source.finish();
        Freezing device;
        device.frames = pending == split_prefill ? 12288 : 6144;
        device.frozen = 348300;
        Session<Freezing, ManualClock> session(device);
        auto content = settings;
        content.total_frames = pending == wrong_length ? 12288 : 0;
        if (pending == split_prefill) device.release_error = Endpoint::disconnected;
        auto status = session.start(L"id", source.queue, content, ddplus_atmos);
        if (pending == split_prefill) {
            CHECK(status.state == State::interrupted && session.can_retry_start());
            device.release_error = 0;
            device.frames = 6144;
            status = session.retry_start(L"smaller", source.queue);
        }
        CHECK(status.state == State::running);
        if (pending == deferred) {
            device.get_error = Endpoint::buffer_error;
            CHECK(session.pump(80).state == State::running);
        }
        device.wait_error = Endpoint::timed_out;
        status = session.pump(80);
        CHECK(status.state == State::timeout && status.clock_position == 348300 && status.submitted_frames == 6144);
        ooa_transport_period head{};
        CHECK(source.api.peek_output(source.queue, &head) == OOA_TRANSPORT_OK);
        CHECK(head.first_carrier_frame == (pending == deferred || pending == split_prefill ? 12288u : 6144u));
        CHECK(session.probe(L"id", source.queue, settings, ddplus).result == Result::invalid_source);
    }
}

// Lose the clock during the optional precision retry, or during the
// frozen read after an accurate event and a temporarily empty queue.
void lost_programme_clock() {
    using enum Output::Subformat;
    enum Loss { event_retry, poll_retry, frozen_retry, frozen_read, failed_stop };
    struct Disappearing : Endpoint {
        Loss loss{};
        std::uint64_t last{};

        int connect(std::uint64_t& frequency) {
            const auto hr = Endpoint::connect(frequency);
            if (!starts) frequency = 10'000'000;
            return hr;
        }
        int position(std::uint64_t& value, std::uint64_t& stamp) {
            const auto hr = Endpoint::position(value, stamp);
            if (starts != 1 || hr || (loss == poll_retry && !polls)) return hr;
            value = last;
            position_error = disconnected;
            return loss == frozen_read ? 0 : 1;
        }
    };
    constexpr Output::Settings settings{44100, 0x37};
    for (auto loss : {event_retry, poll_retry, frozen_retry, frozen_read, failed_stop}) {
        for (auto tick : {348299u, 348300u}) {
            Source source;
            source.push(eac3_fixture::five_channel_frame(true, true, 1, 1));
            const auto publish = [&] {
                source.push(eac3_fixture::five_channel_frame(false, false, 2, 1));
                source.finish();
            };
            if (loss != frozen_read) publish();
            Disappearing device;
            device.frames = 6144;
            device.loss = loss;
            device.last = tick;
            if (loss == frozen_retry) device.wait_error = Endpoint::timed_out;
            if (loss == failed_stop) device.stop_error = Endpoint::wait_failed;
            Session session(device);
            CHECK(session.start(L"old", source.queue, settings, ddplus_atmos).state == State::running);
            const auto old = session.pump(1000);
            const auto expected = loss == frozen_read ? State::underrun : State::interrupted;
            CHECK(old.state == (loss == frozen_retry ? State::timeout : expected));
            CHECK(old.hresult == (loss == frozen_retry ? Endpoint::timed_out : Endpoint::disconnected));
            CHECK(old.submitted_frames == 6144 && old.clock_position == tick && old.clock_frequency == 10'000'000);
            CHECK(old.qpc_100ns == (loss == poll_retry ? 2u : 1u) && device.reads == old.qpc_100ns + 1);
            CHECK(device.stops == 1 && !device.active);
            if (loss == frozen_read) publish();
            check_ddplus_resume(session, device, source, L"new", old.state, tick == 348300 && loss != failed_stop);
        }
    }
}

// The last writable event can precede both the end of the last packet
// and publication of the next IEC period by the producer.
void declared_programme_tail() {
    using Result = Output::Probe::Result;
    enum Publication { end, change, excess, delayed, unchanged, cancelled };
    struct Publishing : Endpoint {
        Source* producer{};
        Publication next{};
        void wait_for_clock() {
            Endpoint::wait_for_clock();
            if (stops || !producer) return;
            if (next != end) producer->push(dts_fixture::core(384, next == change));
            producer->finish();
        }
    };
    constexpr Output::Settings first{48000, 3, 0, 0, 512}, surround{48000, 0x60f, 0, 0, 512};
    for (auto next : {end, change, excess, delayed, unchanged, cancelled}) {
        Source source(OOA_TRANSPORT_DTS_CORE);
        source.push(dts_fixture::core());
        const bool after_stop = next == delayed || next == unchanged || next == cancelled;
        Publishing device;
        if (!after_stop) device.producer = &source;
        device.next = next;
        Session session(device);
        CHECK(session.start(L"old", source.queue, first).state == State::running);
        const auto old = session.pump(1000);
        CHECK(old.submitted_frames == 512 && old.clock_position == 1536 && device.polls == 1);
        CHECK(device.stops == 1 && device.releases == 1);
        if (next == end) {
            CHECK(old.state == State::drained && device.received == source.wire);
            continue;
        }
        Bytes joined = device.received;
        if (after_stop) {
            CHECK(old.state == State::underrun);
            CHECK(session.resume_programme(L"new", source.queue, surround).state == State::invalid_source);
            if (next == cancelled) session.stop();
            if (next == delayed) {
                // Losing another endpoint before its first buffer preserves
                // the original stereo programme for the late comparison.
                Source other(OOA_TRANSPORT_DTS_CORE);
                other.push(dts_fixture::core(384, true));
                device.get_error = Endpoint::disconnected;
                CHECK(session.start(L"other", other.queue, surround).state == State::interrupted);
                device.get_error = 0;
            }
            source.push(dts_fixture::core(384, next != unchanged));
            source.finish();
        } else CHECK(old.state == (next == change ? State::discontinuity : State::invalid_source));
        ooa_transport_period head{};
        CHECK(source.api.peek_output(source.queue, &head) == OOA_TRANSPORT_OK && head.first_carrier_frame == 512);
        if (next == excess || next == unchanged || next == cancelled) {
            const auto candidate = next == cancelled ? surround : first;
            CHECK(session.probe(L"new", source.queue, candidate).result == Result::invalid_source);
            continue;
        }
        device.get_error = Endpoint::disconnected;
        CHECK(session.resume_programme(L"gone", source.queue, surround).state == State::interrupted);
        device.get_error = 0;
        CHECK(session.resume_programme(L"new", source.queue, surround).state == State::running);
        CHECK(session.pump(1000).state == State::drained);
        joined.insert(joined.end(), device.received.begin(), device.received.end());
        CHECK(joined == source.wire);
    }
}

void drain_deadline() {
    using namespace std::chrono_literals;
    struct Delayed : Endpoint {
        unsigned polls_until_played{};
        int wait(unsigned timeout) {
            CHECK(timeout == 100);
            ManualClock::time += 75ms;
            ticks = 100;
            return 0;
        }
        void wait_for_clock() {
            ManualClock::time += 1ms;
            if (++polls >= polls_until_played) ticks = 3 * frames;
        }
    };
    for (unsigned delay : {24u, 26u}) {
        Delayed device;
        device.frames = 1536;
        device.polls_until_played = delay;
        Source source;
        source.push(eac3_fixture::ac3_mono());
        source.finish();
        Session<Delayed, ManualClock> session(device);
        CHECK(session.start(L"id", source.queue, mono).state == State::running);
        const auto start = ManualClock::now();
        const auto status = session.pump(100);
        CHECK(status.state == (delay == 24 ? State::drained : State::timeout));
        CHECK(ManualClock::now() - start == (delay == 24 ? 99ms : 100ms));
        CHECK(device.stops == 1 && device.releases == 1);
    }
}

void stalled_drain() {
    using namespace std::chrono_literals;
    struct Stalled : Endpoint {
        bool resumes{};
        int wait(unsigned) {
            ManualClock::time += 32ms; // One 1536-frame AC-3 packet at 48 kHz.
            return 0;
        }
        void wait_for_clock() {
            ManualClock::time += 1ms;
            ++polls;
            if (resumes && polls == 15) ticks = 3 * frames;
            if (polls == 17) ticks = 6 * frames;
        }
    };
    for (bool resumes : {true, false}) {
        Stalled device;
        device.frames = 1536;
        device.resumes = resumes;
        Source source;
        source.push(eac3_fixture::ac3_mono());
        source.push(eac3_fixture::ac3_mono());
        source.finish();
        Session<Stalled, ManualClock> session(device);
        CHECK(session.start(L"id", source.queue, mono).state == State::running);
        const auto start = ManualClock::now();
        CHECK(session.pump(80).state == State::running);
        const auto status = session.pump(80);
        // Both packets are submitted. Only a position change at 79 ms
        // permits waiting past the original stall limit for EOF at 81 ms.
        CHECK(status.state == (resumes ? State::drained : State::timeout));
        CHECK(ManualClock::now() - start == (resumes ? 81ms : 80ms));
        CHECK(device.stops == 1 && device.received == source.wire);
    }
}

void stalled_event_wait() {
    using namespace std::chrono_literals;
    struct DelayedEvent : Endpoint {
        std::chrono::microseconds second_delay{};
        int stop() {
            // Lose the clock after a late event or a timed-out wait.
            if (second_delay >= 500us) position_error = disconnected;
            return Endpoint::stop();
        }
        int wait(unsigned timeout) {
            const auto delay = waits == 0 ? 79500us : waits == 1 ? second_delay : 1000us;
            if (delay > std::chrono::milliseconds(timeout)) {
                ++waits;
                ManualClock::time += std::chrono::milliseconds(timeout);
                return timed_out;
            }
            ManualClock::time += delay;
            return Endpoint::wait(timeout);
        }
    };
    struct Timing {
        std::chrono::microseconds worker_gap, event_delay;
    };
    for (const auto [gap, delay] : {Timing{0us, 499us}, Timing{0us, 500us},
                                    Timing{0us, 200ms}, Timing{500us, 0us}}) {
        Source source(OOA_TRANSPORT_TRUEHD_MAT);
        for (const auto& unit : hdmi_fixture::mat_units()) source.push(unit);
        source.finish();
        DelayedEvent device;
        device.frames = 2304;
        device.second_delay = delay;
        Session<DelayedEvent, ManualClock> session(device);
        CHECK(session.start(L"id", source.queue, stereo).state == State::running);
        const auto start = ManualClock::now();
        auto status = session.pump(80);
        CHECK(status.state == State::running && status.clock_position == 0);
        ManualClock::time += gap;
        status = session.pump(80);
        if (gap + delay < 500us) {
            CHECK(status.state == State::running && status.clock_position == 3 * device.frames);
            while (status.state == State::running) status = session.pump(80);
            CHECK(status.state == State::drained && device.received == source.wire);
        } else {
            // A late clock advance and a missing event both end the run.
            // WaitForSingleObject can only express the last 500 us as 1 ms.
            CHECK(status.state == State::timeout && status.submitted_frames == 2 * device.frames);
            CHECK(ManualClock::now() - start == (delay == 200ms ? 80500us : 80ms));
            CHECK(status.hresult == (delay == 500us ? Endpoint::disconnected :
                                     delay == 200ms ? Endpoint::timed_out : 0));
            CHECK(status.clock_position == (delay == 500us ? 3 * device.frames : 0));
            CHECK(device.waits == (gap == 500us ? 1u : 2u));
            CHECK(device.releases == 2 && device.stops == 1 && !device.active);
            ooa_transport_period next{};
            CHECK(source.api.peek_output(source.queue, &next) == OOA_TRANSPORT_OK);
            CHECK(next.first_carrier_frame == status.submitted_frames);
        }
    }
}

// Stop freezes the endpoint after the last event, before the clock is released.
void stopped_clock() {
    struct Freezing : Endpoint {
        std::uint64_t stop_at{};
        int stop() {
            const auto hr = Endpoint::stop();
            ticks = stop_at;
            return hr;
        }
        void close() {
            ticks = 0;
            Endpoint::close();
        }
    };
    const auto units = eac3_fixture::numbered_ac3_mono(4);
    Source whole;
    for (const auto& unit : units) whole.push(unit);
    whole.finish();
    // At three ticks per carrier frame, tick 4608 ends the first AC-3 AU.
    const auto switch_endpoint = [&](unsigned tick, State reason) {
        Source source;
        // Two periods leave 768 frames for the third packet. A stalled
        // producer leaves the queue open while the endpoint is stopped.
        const bool short_read = reason == State::underrun;
        for (unsigned i = 0; i < (short_read ? 2 : units.size()); ++i) source.push(units[i]);
        if (!short_read) source.finish();
        Freezing device;
        device.frames = 1152;
        Session session(device);
        auto settings = mono;
        if (reason == State::invalid_source) settings.total_frames = 2304; // The second AU continues.
        CHECK(session.start(L"old", source.queue, settings).state == State::running);
        auto before = session.pump(1000);
        CHECK(before.state == State::running && !before.clock_position && before.submitted_frames == 2304);
        if (reason == State::unavailable) {
            // Two events without a writable buffer. Packet 3 has left the
            // queue, but only packets 1 and 2 can play through Stop.
            device.get_error = Endpoint::buffer_error;
            before = session.pump(1000);
            CHECK(before.state == State::running && before.submitted_frames == 2304);
        }
        device.stop_at = tick;
        device.imprecise = 2;
        if (reason == State::timeout) device.wait_error = Endpoint::timed_out;
        const auto stopped = reason == State::stopped ? session.stop() : session.pump(1000);
        CHECK(stopped.state == reason && stopped.hresult == (device.wait_error ? device.wait_error : device.get_error));
        CHECK(stopped.clock_position == tick && stopped.trailing_frames == (short_read ? 768u : 0u));
        const bool event = reason != State::stopped && !device.wait_error;
        CHECK(stopped.qpc_100ns == before.qpc_100ns + (event ? 3 : 2) && stopped.clock_frequency == 144000);
        if (reason == State::unavailable || reason == State::invalid_source) {
            ooa_transport_period head{};
            CHECK(source.api.peek_output(source.queue, &head) == OOA_TRANSPORT_OK);
            CHECK(head.first_carrier_frame == (reason == State::unavailable ? 3456u : 2304u));
        }
        CHECK(stopped.submitted_frames == 2304 && device.received.size() == 2304 * 4);
        CHECK(session.stop().qpc_100ns == stopped.qpc_100ns && device.stops == 1);
        const auto elapsed = stopped.clock_position * stopped.carrier_rate_hz / stopped.clock_frequency;
        const auto resume = elapsed / 1536;
        CHECK(resume == (tick < 4608 ? 0u : 1u));
        Bytes played(device.received.begin(), device.received.begin() + resume * 6144);
        CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
        for (auto i = resume; i < units.size(); ++i) source.push(units[i]);
        source.finish();
        device.wait_error = device.get_error = 0;
        device.frames = 512;
        auto status = session.start(L"new", source.queue, mono);
        while (status.state == State::running) status = session.pump(1000);
        CHECK(status.state == State::drained);
        played.insert(played.end(), device.received.begin(), device.received.end());
        CHECK(played == whole.wire);
    };
    for (const auto reason : {State::stopped, State::timeout, State::underrun, State::unavailable, State::invalid_source})
        for (unsigned tick : {4607u, 4608u, 4609u}) switch_endpoint(tick, reason);

    // A temporary GetBuffer failure leaves the third 12 ms packet in the
    // adapter. A stopped clock beyond the second packet cannot confirm it.
    const auto pending_mat = [](unsigned tick, bool timeout) {
        Source mat(OOA_TRANSPORT_TRUEHD_MAT);
        for (const auto& unit : hdmi_fixture::surround96()) mat.push(unit);
        mat.finish();
        Freezing device;
        device.frames = 2304;
        Session session(device);
        CHECK(session.start(L"mat", mat.queue, {96000, 0x63f}, Output::Subformat::mat_2_1).state == State::running);
        CHECK(session.pump(1000).state == State::running);
        device.get_error = Endpoint::buffer_error;
        const auto before = session.pump(1000);
        CHECK(before.state == State::running && before.clock_position == 6912 && before.submitted_frames == 4608);
        device.stop_at = tick;
        if (timeout) device.wait_error = Endpoint::timed_out;
        const auto stopped = timeout ? session.pump(1000) : session.stop();
        CHECK(stopped.state == (timeout ? State::timeout : tick > 13824 ? State::discontinuity : State::stopped));
        CHECK(stopped.hresult == (timeout ? Endpoint::timed_out : 0));
        CHECK(stopped.clock_position == tick && stopped.clock_frequency == 576000);
        CHECK(stopped.carrier_rate_hz == 192000 && stopped.submitted_frames == 4608);
        CHECK(!session.can_retry_start() && device.received.size() == 4608 * 16);
        CHECK(std::equal(device.received.begin(), device.received.end(), mat.wire.begin()));
        ooa_transport_period head{};
        CHECK(mat.api.peek_output(mat.queue, &head) == OOA_TRANSPORT_OK && head.first_carrier_frame == 6912);
    };
    for (unsigned tick : {11520u, 13824u, 13825u})
        for (bool timeout : {false, true}) pending_mat(tick, timeout);
}

void stopped_clock_failures() {
    enum Fault { stop_failed, read_failed, retry_failed, backwards, qpc_backwards };
    for (const auto fault : {stop_failed, read_failed, retry_failed, backwards, qpc_backwards}) {
        Source source;
        source.push(eac3_fixture::ac3_mono());
        source.finish();
        Endpoint device;
        Session session(device);
        CHECK(session.start(L"old", source.queue, mono).state == State::running);
        CHECK(session.pump(1000).state == State::running);
        const auto before = session.pump(1000);
        CHECK(before.state == State::running && before.clock_position == 1536);
        if (fault == stop_failed) device.stop_error = Endpoint::disconnected;
        if (fault == read_failed || fault == retry_failed) {
            device.imprecise = fault == retry_failed ? 1 : 0;
            device.position_error = Endpoint::disconnected;
        }
        device.ticks = fault == backwards ? 1535 : 3072;
        if (fault == qpc_backwards) device.qpc = 0;
        const auto stopped = session.stop();
        const bool lost = fault == stop_failed || fault == read_failed || fault == retry_failed;
        CHECK(stopped.state == (lost ? State::interrupted : State::discontinuity));
        CHECK(stopped.hresult == (lost ? Endpoint::disconnected : 0));
        CHECK(stopped.clock_position == (fault == retry_failed ? 3072 : before.clock_position));
        CHECK(stopped.qpc_100ns == before.qpc_100ns + (fault == retry_failed));
        CHECK(stopped.submitted_frames == before.submitted_frames && !device.active);
        if (fault == stop_failed) CHECK(device.reads == 2);
    }
}

void imprecise_clock() {
    // Three MAT periods span five device packets. Both readings on every
    // event and on the final drain poll report reduced precision.
    Source source(OOA_TRANSPORT_TRUEHD_MAT);
    for (const auto& unit : hdmi_fixture::mat_units()) source.push(unit);
    source.finish();
    Endpoint device;
    device.frames = 2304;
    device.imprecise = 2 * (5 + 1);
    Session session(device);
    auto status = session.start(L"id", source.queue, stereo);
    while (status.state == State::running) status = session.pump(1000);
    CHECK(status.state == State::drained && !status.hresult && device.received == source.wire);
    CHECK(device.waits == 5 && device.polls == 1 && device.reads == 12);
    CHECK(status.submitted_frames == 11520 && status.clock_position == 3 * status.submitted_frames);
    CHECK(status.qpc_100ns == device.reads && device.stops == 1);

    // The retry looks monotonic relative to the previous event, but
    // regresses from the successful S_FALSE reading at the AU boundary.
    struct Regression : Endpoint {
        bool counter{};
        int position(std::uint64_t& value, std::uint64_t& stamp) {
            const auto hr = Endpoint::position(value, stamp);
            if (hr == 1) {
                if (counter) qpc -= 2;
                else --ticks;
            }
            return hr;
        }
    };
    for (bool stopping : {false, true}) {
        for (bool counter : {false, true}) {
            Source ac3;
            for (const auto& au : eac3_fixture::numbered_ac3_mono(3)) ac3.push(au);
            ac3.finish();
            Regression endpoint;
            endpoint.frames = 1536;
            endpoint.counter = counter;
            Session output(endpoint);
            CHECK(output.start(L"id", ac3.queue, mono).state == State::running);
            const auto before = output.pump(1000);
            CHECK(before.state == State::running && before.clock_position == 0);
            endpoint.ticks = 4608;
            endpoint.imprecise = 1;
            const auto result = stopping ? output.stop() : output.pump(1000);
            CHECK(result.state == State::discontinuity && !result.hresult);
            CHECK(result.clock_position == 4608 && result.qpc_100ns == before.qpc_100ns + 1);
            CHECK(result.submitted_frames == 3072 && endpoint.received.size() == 12288);
            ooa_transport_period next{};
            CHECK(ac3.api.peek_output(ac3.queue, &next) == OOA_TRANSPORT_OK && next.first_carrier_frame == 3072);
        }
    }
}

void clock_retry_deadline() {
    using namespace std::chrono_literals;
    struct Delayed : Endpoint {
        bool advances{};
        std::chrono::milliseconds retry_delay{};
        int wait(unsigned timeout) {
            if (!waits) ManualClock::time += 75ms;
            if (waits == 1) {
                ManualClock::time += 4ms;
                imprecise = 1;
            }
            return Endpoint::wait(timeout);
        }
        int position(std::uint64_t& value, std::uint64_t& stamp) {
            const auto hr = Endpoint::position(value, stamp);
            if (hr == 1 && !advances) value = 0;
            if (reads == 3) ManualClock::time += retry_delay;
            return hr;
        }
    };
    // S_FALSE arrives at 79 ms. It can renew the 80 ms stall limit
    // but the second pump itself still expires at 155 ms.
    for (const auto delay : {2ms, 76ms}) {
        for (bool advances : {false, true}) {
            Source mat(OOA_TRANSPORT_TRUEHD_MAT);
            for (const auto& au : hdmi_fixture::surround96()) mat.push(au);
            mat.finish();
            Delayed device;
            device.frames = 2304;
            device.advances = advances;
            device.retry_delay = delay;
            Session<Delayed, ManualClock> output(device);
            auto result = output.start(L"mat", mat.queue, {96000, 0x63f}, Output::Subformat::mat_2_1);
            while (result.state == State::running) result = output.pump(80);
            if (advances && delay == 2ms) {
                CHECK(result.state == State::drained && device.received == mat.wire);
                CHECK(result.submitted_frames == 11520 && result.clock_position == 34560);
            } else {
                CHECK(result.state == State::timeout && result.submitted_frames == 4608);
                CHECK(result.clock_position == 6912 && device.received.size() == 73728);
                ooa_transport_period next{};
                CHECK(mat.api.peek_output(mat.queue, &next) == OOA_TRANSPORT_OK && next.first_carrier_frame == 4608);
            }
        }
    }
}

// A regressing position or QPC at the deadline retires the clock. A
// later value at the AU boundary must not replace the last valid pair.
void clock_regression_at_deadline() {
    using namespace std::chrono_literals;
    struct Regressing : Endpoint {
        bool retry{}, counter{};
        int position(std::uint64_t& value, std::uint64_t& stamp) {
            ++reads;
            if (reads == 1) {
                value = 4607;
                stamp = 300;
                return retry ? 1 : 0;
            }
            if (active) {
                ManualClock::time += 80ms;
                value = counter ? 4608 : 4606;
                stamp = counter ? 299 : 301;
            } else {
                value = 4608;
                stamp = 302;
            }
            return 0;
        }
    };
    for (bool retry : {false, true}) {
        for (bool counter : {false, true}) {
            Source source;
            source.push(eac3_fixture::ac3_mono());
            if (retry) source.push(eac3_fixture::ac3_mono());
            source.finish();
            Regressing device;
            device.frames = 1536;
            device.retry = retry;
            device.counter = counter;
            Session<Regressing, ManualClock> session(device);
            CHECK(session.start(L"old", source.queue, mono).state == State::running);
            const auto stopped = session.pump(80);
            CHECK(stopped.state == State::timeout && !stopped.hresult);
            CHECK(stopped.clock_position == 4607 && stopped.qpc_100ns == 300);
            CHECK(device.reads == 2 && device.stops == 1 && device.polls == (retry ? 0u : 1u));
            CHECK(stopped.submitted_frames == 1536 && device.received.size() == 6144);
            if (retry) {
                ooa_transport_period head{};
                CHECK(source.api.peek_output(source.queue, &head) == OOA_TRANSPORT_OK);
                CHECK(head.first_carrier_frame == 1536);
            }
        }
    }
}

void failures() {
    Endpoint device;
    Session session(device);
    Source unsupported;
    unsupported.push(eac3_fixture::ac3_mono());
    device.open_error = Endpoint::unsupported;
    CHECK(session.start(L"id", unsupported.queue, mono).state == State::unsupported_format);
    CHECK(device.periods.empty() && !device.gets);
    device.open_error = 0;
    CHECK(session.start(L"alternate", unsupported.queue, mono).state == State::running);
    CHECK(session.stop().state == State::stopped);

    for (int error : {Endpoint::timed_out, Endpoint::disconnected}) {
        Source source;
        source.push(eac3_fixture::ac3_mono());
        CHECK(session.start(L"id", source.queue, mono).state == State::running);
        if (error == Endpoint::timed_out) device.wait_error = error;
        if (error == Endpoint::disconnected) device.get_error = error;
        auto status = session.pump(1000);
        CHECK(status.state == Endpoint::failure(error) && status.hresult == error);
        CHECK(status.submitted_frames == 512 && !device.active);
        device.wait_error = device.get_error = 0;
    }

    struct ClockJump : Endpoint {
        int position(std::uint64_t& value, std::uint64_t& timestamp) {
            const auto hr = Endpoint::position(value, timestamp);
            if (reads == 4) value = 0;
            return hr;
        }
    } jump;
    Session moving(jump);
    Source source;
    source.push(eac3_fixture::ac3_mono());
    source.finish();
    CHECK(moving.start(L"id", source.queue, mono).state == State::running);
    CHECK(moving.pump(1000).state == State::running);
    CHECK(moving.pump(1000).state == State::running);
    jump.imprecise = 2; // Reduced precision still requires a monotonic clock.
    CHECK(moving.pump(1000).state == State::discontinuity);
    CHECK(jump.stops == 1 && !jump.polls);
}
// Drop the selected endpoint at each failure point, then follow the host
// recovery steps: stop, reset, refill from an AU at or before the last
// confirmed play position and reopen. Every AC-3 frame is independent.
// The frames received before that AU plus those received after the reopen
// must reproduce the uninterrupted carrier exactly.
void dropout_recovery() {
    constexpr unsigned units = 6, period = 1536;
    const auto frames = eac3_fixture::numbered_ac3_mono(units);
    Source whole;
    for (const auto& frame : frames) whole.push(frame);
    whole.finish();
    const auto& full = whole.wire;
    CHECK(full.size() == 4u * units * period);
    enum Fault { lost_wait, lost_clock, lost_retry, lost_buffer, lost_release, events_stop };
    for (const unsigned buffer : {512u, 1152u}) {
        const unsigned packets = units * period / buffer;
        for (const auto fault : {lost_wait, lost_clock, lost_retry, lost_buffer, lost_release, events_stop}) {
            for (const unsigned pumps : {0u, 1u, packets / 2, packets - 2, packets - 1}) {
                // The last pump only drains, so no packet is left to fail.
                // Losing the endpoint there still interrupts the wait or clock.
                const bool packet_fault = fault == lost_buffer || fault == lost_release;
                if (packet_fault && pumps == packets - 1) continue;
                Source source;
                for (const auto& frame : frames) source.push(frame);
                source.finish();
                Endpoint device;
                device.frames = buffer;
                Session session(device);
                auto status = session.start(L"selected", source.queue, mono);
                CHECK(status.state == State::running);
                for (unsigned i = 0; i < pumps; ++i) {
                    status = session.pump(1000);
                    CHECK(status.state == State::running);
                }
                const auto before = status;
                CHECK(before.submitted_frames == (pumps + 1) * buffer);
                CHECK(before.clock_position == 3 * (pumps ? pumps - 1 : 0) * buffer);
                switch (fault) {
                case lost_wait: device.wait_error = Endpoint::disconnected; break;
                case lost_clock: device.position_error = Endpoint::disconnected; break;
                case lost_retry: device.imprecise = 1; device.position_error = Endpoint::disconnected; break;
                case lost_buffer: device.get_error = Endpoint::disconnected; break;
                case lost_release: device.release_error = Endpoint::disconnected; break;
                case events_stop: device.wait_error = Endpoint::timed_out; break;
                }
                status = session.pump(1000);
                CHECK(status.state == (fault == events_stop ? State::timeout : State::interrupted));
                CHECK(status.hresult == (fault == events_stop ? Endpoint::timed_out : Endpoint::disconnected));
                CHECK(!device.active && device.stops == 1 && !device.acquired);
                CHECK(status.submitted_frames == before.submitted_frames);
                // This endpoint reports the start of the last packet in
                // three ticks per frame. A failed retry retains S_FALSE,
                // and a wait timeout can still read the frozen clock.
                const auto confirmed = fault == lost_wait || fault == lost_clock ? (pumps ? pumps - 1 : 0) : pumps;
                CHECK(status.clock_frequency == 3 * mono.content_rate_hz);
                CHECK(status.clock_position == 3 * confirmed * buffer);
                const auto played = status.clock_position * status.carrier_rate_hz / status.clock_frequency;
                CHECK(played == confirmed * buffer);
                CHECK(device.received.size() == 4 * status.submitted_frames);
                CHECK(!std::memcmp(device.received.data(), full.data(), device.received.size()));
                // Later calls keep the terminal state and touch neither side.
                const auto gets = device.gets;
                CHECK(session.pump(1000).state == status.state && device.gets == gets);

                const auto resume = static_cast<unsigned>(played / period);
                const Bytes kept(device.received.begin(), device.received.begin() + 4 * resume * period);
                const auto refill = [&] {
                    CHECK(source.api.reset(source.queue) == OOA_TRANSPORT_OK);
                    for (unsigned i = resume; i < units; ++i) source.push(frames[i]);
                    source.finish();
                };
                refill();
                device.wait_error = device.position_error = device.get_error = device.release_error = 0;
                const unsigned remaining = (units - resume) * period;
                auto reopen = [&] {
                    const auto starts = device.starts;
                    auto next = session.start(L"replacement", source.queue, mono);
                    CHECK(next.state == State::running && !next.clock_position && device.id == L"replacement");
                    CHECK(next.submitted_frames == device.frames && device.starts == starts + 1);
                    for (unsigned n = 0; n < remaining / device.frames && next.state == State::running; ++n)
                        next = session.pump(1000);
                    CHECK(next.clock_position == next.submitted_frames * 3);
                    CHECK(device.received.size() == 4 * next.submitted_frames);
                    return next;
                };
                status = reopen();
                // Resuming at an AU moves the end of the stream relative to
                // the packet grid. A device buffer that divided the whole
                // stream can leave a partial last packet in the remainder.
                if (remaining % buffer) {
                    CHECK(status.state == State::incomplete_packet);
                    CHECK(status.trailing_frames == remaining % buffer);
                    CHECK(status.submitted_frames == remaining - remaining % buffer);
                    CHECK(!std::memcmp(device.received.data(), full.data() + kept.size(), device.received.size()));
                    // Reopen with a buffer that divides every AC-3 period.
                    device.frames = 512;
                    refill();
                    status = reopen();
                }
                CHECK(status.state == State::drained && !status.hresult && !status.trailing_frames);
                CHECK(status.submitted_frames == remaining);
                Bytes joined = kept;
                joined.insert(joined.end(), device.received.begin(), device.received.end());
                CHECK(joined == full);
            }
        }
    }
}
} // namespace

int main() {
    carriers();
    probe_formats();
    truehd_subformats();
    ddplus_programmes();
    ddplus_boundaries();
    ddplus_speaker_changes();
    negotiation_and_restart();
    first_buffer_loss();
    prefill_retry();
    short_prefill_retry();
    retry_packet_size();
    fractional_programme_end();
    requested_packet_frames();
    programme_switch();
    programme_chain();
    programme_length();
    programme_boundary_ownership();
    extension_rate();
    short_packet();
    buffer_retry();
    clock_overrun();
    clock_tick_boundary();
    frozen_programme_boundary();
    lost_programme_clock();
    declared_programme_tail();
    drain_deadline();
    stalled_drain();
    stalled_event_wait();
    stopped_clock();
    stopped_clock_failures();
    imprecise_clock();
    clock_retry_deadline();
    clock_regression_at_deadline();
    failures();
    dropout_recovery();
    return 0;
}
