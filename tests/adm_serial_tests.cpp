// SPDX-License-Identifier: Apache-2.0
#include "ooa/adm_serial.hpp"
#include "../src/adm/serial_delivery.hpp"
#if OOA_TEST_ADM_RENDERER
#include "ooa/renderer.hpp"
#endif

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <iterator>
#include <limits>
#include <regex>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

namespace {

using namespace ooa;
using namespace std::string_view_literals;

void check(bool condition, const char* description, int line) {
    if (!condition) throw std::runtime_error("line " + std::to_string(line) + ": " + description);
}
#define CHECK(...) check(static_cast<bool>((__VA_ARGS__)), #__VA_ARGS__, __LINE__)

template <class Operation>
AdmDiagnostic rejects(AdmErrorKind kind, AdmStage stage, Operation operation, int line) {
    try {
        operation();
    } catch (const AdmReaderError& error) {
        const auto& diagnostic = error.diagnostic();
        if (diagnostic.kind != kind || diagnostic.stage != stage)
            throw std::runtime_error("line " + std::to_string(line) + ": unexpected ADM diagnostic: " +
                                     diagnostic.message);
        return diagnostic;
    }
    throw std::runtime_error("line " + std::to_string(line) + ": expected an ADM diagnostic");
}
#define REJECTS(kind, stage, ...) rejects(kind, stage, __VA_ARGS__, __LINE__)

// Two mono objects whose blocks follow the 960-sample (20 ms) frames. Even
// blocks jump; odd blocks ramp from their predecessor, so losing a block
// across frames changes the output.
constexpr std::uint32_t rate = 48000, frame_samples = 960, frames = 6, total = frames * frame_samples;

std::string time(unsigned hours, unsigned frame) {
    char text[32];
    std::snprintf(text, sizeof text, "%02u:00:00.%05u", hours, frame * 2000);
    return text;
}

std::string block(unsigned channel, unsigned k, int shift = 0) {
    const int azimuth = (channel == 1 ? -30 + 12 * static_cast<int>(k) : 40 - 10 * static_cast<int>(k)) + shift;
    char id[32];
    std::snprintf(id, sizeof id, "AB_0003100%u_%08X", channel, k + 1);
    return "<audioBlockFormat audioBlockFormatID=\"" + std::string(id) + "\" rtime=\"" + time(0, k) +
           "\" duration=\"00:00:00.02000\"><position coordinate=\"azimuth\">" + std::to_string(azimuth) +
           "</position><position coordinate=\"elevation\">" + std::to_string(channel == 1 ? 0 : 10) +
           "</position><position coordinate=\"distance\">1</position>" +
           (k % 2 == 0 ? "<jumpPosition>1</jumpPosition>" : "") + "</audioBlockFormat>";
}

// The values of block k as a channel's initialization block.
std::string initial_block(unsigned channel, unsigned k) {
    auto text = block(channel, k);
    const auto times = text.find(" rtime=");
    const auto end = text.find('>', times);
    text = text.substr(0, times) + " initializeBlock=\"1\"" + text.substr(end);
    const auto id = text.find("AB_");
    return text.replace(id + 12, 8, "00000000");
}

std::string channel(unsigned which, const std::vector<unsigned>& blocks, std::string_view extra = {}) {
    const auto n = std::to_string(which);
    std::string text = "<audioChannelFormat audioChannelFormatID=\"AC_0003100" + n +
                       "\" audioChannelFormatName=\"c" + n + "\" typeLabel=\"0003\" typeDefinition=\"Objects\">";
    text += extra;
    for (const auto k : blocks) text += block(which, k);
    return text + "</audioChannelFormat>";
}

std::string content(bool both = true) {
    return std::string("<audioContent audioContentID=\"ACO_1001\" audioContentName=\"c\">"
                       "<audioObjectIDRef>AO_1001</audioObjectIDRef>") +
           (both ? "<audioObjectIDRef>AO_1002</audioObjectIDRef>" : "") + "</audioContent>";
}

std::string point_object(const std::string& n, const std::string& controls = {}) {
    return "<audioObject audioObjectID=\"AO_100" + n + "\" audioObjectName=\"o" + n +
           "\"><audioPackFormatIDRef>AP_0003100" + n + "</audioPackFormatIDRef><audioTrackUIDRef>ATU_0000000" +
           n + "</audioTrackUIDRef>" + controls + "</audioObject>";
}

std::string static_elements(const std::string& first_controls = {}) {
    std::string text = "<audioProgramme audioProgrammeID=\"APR_1001\" audioProgrammeName=\"p\" "
                       "start=\"10:00:00.00000\"><audioContentIDRef>ACO_1001</audioContentIDRef></audioProgramme>" +
                       content();
    for (const std::string n : {"1", "2"}) {
        text += point_object(n, n == "1" ? first_controls : "") +
                "<audioPackFormat audioPackFormatID=\"AP_0003100" + n +
                "\" audioPackFormatName=\"p" + n + "\" typeLabel=\"0003\" typeDefinition=\"Objects\">"
                "<audioChannelFormatIDRef>AC_0003100" + n + "</audioChannelFormatIDRef></audioPackFormat>"
                "<audioTrackUID UID=\"ATU_0000000" + n + "\"><audioChannelFormatIDRef>AC_0003100" + n +
                "</audioChannelFormatIDRef><audioPackFormatIDRef>AP_0003100" + n +
                "</audioPackFormatIDRef></audioTrackUID>";
    }
    return text;
}

// Object 1 plays from PCM track 2 and object 2 from track 1.
constexpr auto transport = "<transportTrackFormat transportID=\"TP_0001\" numTracks=\"2\" numIDs=\"2\">"
                           "<audioTrack trackID=\"1\"><audioTrackUIDRef>ATU_00000002</audioTrackUIDRef></audioTrack>"
                           "<audioTrack trackID=\"2\"><audioTrackUIDRef>ATU_00000001</audioTrackUIDRef></audioTrack>"
                           "</transportTrackFormat>"sv;

struct FrameText {
    unsigned k;
    std::string_view type = "full";
    std::string afe;
    bool with_transport = true;
    std::string changed{};
    std::string attributes{}; // Extra frameFormat attributes.
    unsigned counter = 0;     // Defaults to k + 1.
    bool namespaced = false;
    unsigned chunk = 0;          // A divided frame's chunk index.
    std::string format_children{}; // Such as chunkAdmElement.
};

std::string frame(const FrameText& f) {
    char id[24];
    std::snprintf(id, sizeof id, "FF_%08X", f.counter ? f.counter : f.k + 1);
    if (f.chunk) std::snprintf(id + 11, sizeof id - 11, "_%02X", f.chunk);
    std::string text = std::string("<?xml version=\"1.0\"?><frame version=\"ITU-R_BS.2125-1\"") +
                       (f.namespaced ? " xmlns=\"urn:metadata-schema:adm\"" : "") +
                       "><frameHeader><frameFormat frameFormatID=\"" + id + "\" start=\"" + time(10, f.k) +
                       "\" duration=\"00:00:00.02000\" type=\"" + std::string(f.type) +
                       "\" flowID=\"0f3c2a7e-6f8b-4c1d-9a51-2c7d3e4b5a60\"" + f.attributes + ">";
    if (!f.changed.empty()) text += "<changedIDs>" + f.changed + "</changedIDs>";
    text += f.format_children + "</frameFormat>";
    if (f.with_transport) text += transport;
    text += "</frameHeader>";
    if (f.namespaced)
        text += "<coreMetadata><format><audioFormatExtended>" + f.afe + "</audioFormatExtended></format></coreMetadata>";
    else
        text += "<audioFormatExtended>" + f.afe + "</audioFormatExtended>";
    return text + "</frame>";
}

FrameText full(unsigned k) { return {k, "full", static_elements() + channel(1, {k}) + channel(2, {k})}; }

FrameText intermediate(unsigned k) { return {k, "intermediate", channel(1, {k}) + channel(2, {k}), false}; }

const std::vector<float>& pcm() {
    static const auto samples = [] {
        std::vector<float> out(std::size_t{total} * 2);
        std::uint32_t state = 12345;
        for (auto& sample : out) {
            state = state * 1664525u + 1013904223u;
            sample = static_cast<float>(static_cast<std::int16_t>(state >> 16)) / 32768.0f;
        }
        return out;
    }();
    return samples;
}

std::unique_ptr<AdmSerialReader> reader(AdmSerialOptions options = {}) {
    options.sample_rate = rate;
    options.channels = 2;
    if (!options.epoch) options.epoch = 7;
    return AdmSerialReader::create(std::move(options));
}

// Rendered output on the programme sample clock.
struct Output {
    std::vector<std::vector<float>> planes;
    std::vector<bool> written = std::vector<bool>(total);
    std::size_t elements{};
};

struct Render {
#if OOA_TEST_ADM_RENDERER
    std::unique_ptr<EarRenderer> renderer;
#endif
    Output out;

    explicit Render(std::uint64_t epoch) {
#if OOA_TEST_ADM_RENDERER
        auto setup = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), rate, epoch);
        CHECK(setup.renderer && setup.renderer->supports_objects());
        renderer = std::move(setup.renderer);
        out.planes.assign(6, std::vector<float>(total));
#else
        (void)epoch;
#endif
    }

    void reset([[maybe_unused]] std::uint64_t epoch) {
#if OOA_TEST_ADM_RENDERER
        renderer->reset(epoch);
#endif
    }

    void add(const SceneFrame& frame) {
        const auto& info = frame.data().info;
        out.elements = std::max(out.elements, frame.data().elements.size());
        for (std::size_t i = 0; i < info.sample_count; ++i) out.written[info.start_sample + i] = true;
#if OOA_TEST_ADM_RENDERER
        const auto rendered = renderer->process(frame);
        CHECK(rendered.error == RenderError::none && rendered.audio);
        for (std::size_t c = 0; c < rendered.audio->planes.size(); ++c)
            std::copy(rendered.audio->planes[c].begin(), rendered.audio->planes[c].end(),
                      out.planes[c].begin() + info.start_sample);
#endif
    }
};

// Reads frame k's PCM in uneven chunks. A frame outside the test's programme
// clock (before a programme start is known) is read but not rendered.
void play(AdmSerialReader& serial, unsigned k, Render& render) {
    const auto& samples = pcm();
    std::size_t offset = std::size_t{k} * frame_samples * 2;
    std::uint32_t chunk = 397;
    while (auto scene = serial.read(samples.data() + offset, chunk)) {
        const auto& info = scene->data().info;
        if (info.start_sample < total) {
            CHECK(info.start_sample == static_cast<std::int64_t>(offset / 2));
            render.add(*scene);
        }
        offset += std::size_t{info.sample_count} * 2;
        chunk = chunk == 397 ? 1000 : 397;
    }
}

void play(AdmSerialReader& serial, unsigned k, const AdmSerialFrame& header) {
    Render render(header.epoch);
    play(serial, k, render);
}

void put(std::string& bytes, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i) bytes.push_back(static_cast<char>(value >> (8 * i)));
}

std::string chunk(std::string_view id, std::string_view payload) {
    std::string bytes(id);
    put(bytes, payload.size(), 4);
    bytes.append(payload);
    if (payload.size() % 2) bytes.push_back('\0');
    return bytes;
}

// The same metadata and PCM read whole from a BW64 file, from sample start on.
Output reference(std::uint64_t start = 0) {
    std::string fmt;
    for (const auto& [value, width] : {std::pair<std::uint64_t, unsigned>{1, 2}, {2, 2}, {rate, 4},
                                       {rate * 4, 4}, {4, 2}, {16, 2}})
        put(fmt, value, width);
    std::string data;
    for (const auto sample : pcm())
        put(data, static_cast<std::uint16_t>(static_cast<std::int16_t>(sample * 32768.0f)), 2);
    std::string rows;
    put(rows, 2, 2);
    put(rows, 2, 2);
    for (const auto& [track, uid, ref, pack] :
         {std::tuple{1u, "ATU_00000002"sv, "AC_00031002_00"sv, "AP_00031002"sv},
          std::tuple{2u, "ATU_00000001"sv, "AC_00031001_00"sv, "AP_00031001"sv}}) {
        put(rows, track, 2);
        rows.append(uid).append(ref).append(pack).append(1, '\0');
    }
    std::vector<unsigned> all(frames);
    for (unsigned k = 0; k < frames; ++k) all[k] = k;
    const auto axml = "<audioFormatExtended version=\"ITU-R_BS.2076-2\">" + static_elements() + channel(1, all) +
                      channel(2, all) + "</audioFormatExtended>";
    const auto body = chunk("fmt ", fmt) + chunk("chna", rows) + chunk("axml", axml) + chunk("data", data);
    std::string file = "RIFF";
    put(file, 4 + body.size(), 4);
    file += "WAVE" + body;
    auto input = AdmReader::open(std::make_unique<std::istringstream>(file), {.epoch = 3});
    input->seek(start, 3);
    Render render(3);
    while (auto scene = input->read(500)) render.add(*scene);
    return std::move(render.out);
}

void same(const Output& expected, const Output& actual, std::uint64_t from = 0) {
    CHECK(expected.elements == actual.elements);
    for (std::size_t i = from; i < total; ++i) CHECK(actual.written[i]);
    for (std::size_t c = 0; c < expected.planes.size(); ++c)
        for (std::size_t i = from; i < total; ++i)
            CHECK(std::abs(expected.planes[c][i] - actual.planes[c][i]) <= 1e-5f);
}

// Plays a flow, resetting the renderer when the epoch changes.
Output stream(AdmSerialReader& serial, const std::vector<FrameText>& flow,
              std::vector<AdmSerialFrame>* headers = {}) {
    Render render(7);
    std::uint64_t epoch = 7;
    for (const auto& f : flow) {
        const auto header = serial.push(frame(f));
        if (header.epoch != epoch) render.reset(epoch = header.epoch);
        if (headers) headers->push_back(header);
        play(serial, f.k, render);
    }
    return std::move(render.out);
}

void full_flow() {
    auto serial = reader();
    std::vector<FrameText> flow;
    for (unsigned k = 0; k < frames; ++k) flow.push_back(full(k));
    std::vector<AdmSerialFrame> headers;
    same(reference(), stream(*serial, flow, &headers));
    CHECK(headers.size() == frames);
    for (unsigned k = 0; k < frames; ++k) {
        const auto& h = headers[k];
        CHECK(h.status == AdmSerialStatus::presented && h.epoch == 7);
        CHECK(h.header.counter == k + 1 && h.header.type == AdmSerialFrameType::full);
        CHECK(h.header.start_sample == static_cast<std::int64_t>(k * frame_samples));
        CHECK(h.header.sample_count == frame_samples && h.header.transport_tracks);
        CHECK(h.header.flow_id == "0f3c2a7e-6f8b-4c1d-9a51-2c7d3e4b5a60");
    }
    // Blocks no object can reach any more are dropped.
    const auto& axml = *serial->metadata()->axml;
    CHECK(axml.find("rtime=\"00:00:00.10000\"") != std::string::npos);
    CHECK(axml.find("rtime=\"00:00:00.06000\"") == std::string::npos);
    CHECK(serial->metadata()->elements.size() == 2);
}

void sample_count_clock() {
    auto serial = reader();
    Render render(7);
    for (unsigned k = 0; k < frames; ++k) {
        auto text = frame(full(k));
        // Alternate absolute sample counts and long decimals on the same 10 h clock.
        if (k % 2 == 0) {
            const auto stamp = time(10, k);
            text.replace(text.find(stamp), stamp.size(),
                         std::to_string(36000ULL * rate + k * frame_samples) + "S48000");
        }
        const auto header = serial->push(text);
        CHECK(header.epoch == 7 && header.header.start_sample == k * frame_samples);
        play(*serial, k, render);
    }
    same(reference(), render.out);
}

void intermediate_flow() {
    auto serial = reader();
    std::vector<FrameText> flow{full(0)};
    for (unsigned k = 1; k < frames; ++k) flow.push_back(intermediate(k));
    std::vector<AdmSerialFrame> headers;
    same(reference(), stream(*serial, flow, &headers));
    for (const auto& h : headers) CHECK(h.status == AdmSerialStatus::presented && h.epoch == 7);
    CHECK(headers[1].header.type == AdmSerialFrameType::intermediate && !headers[1].header.transport_tracks);

    // Blocks may arrive ahead of their frames; empty frames keep the state.
    auto quiet = reader();
    std::vector<FrameText> sparse{{0, "full", static_elements() + channel(1, {0, 1, 2}) + channel(2, {0, 1, 2})}};
    for (unsigned k = 1; k < 3; ++k) sparse.push_back({k, "intermediate", "", false});
    for (unsigned k = 3; k < frames; ++k) sparse.push_back(intermediate(k));
    same(reference(), stream(*quiet, sparse));
}

void offset_updates() {
    // Shift the authored positions in the opposite direction to the object
    // offset. The combined scene must reproduce the unshifted file on both
    // tracks, including ramps starting from a prior document's last block.
    std::vector<FrameText> flow;
    for (unsigned k = 0; k < frames; ++k) {
        const int offset = k < 2 ? 30 : k < 4 ? -25 : 0;
        const auto controls = "<positionOffset coordinate='azimuth'>" + std::to_string(offset) + "</positionOffset>";
        const bool complete = k == 0 || k == 3 || k == 4;
        FrameText f{k, complete ? "full" : "intermediate", {}, complete};
        if (complete)
            f.afe = static_elements(offset ? controls : "");
        else if (k == 2)
            f.afe = point_object("1", controls);
        f.afe += channel(1, {}, block(1, k, -offset)) + channel(2, {k});
        flow.push_back(std::move(f));
    }
    auto serial = reader();
    same(reference(), stream(*serial, flow));
}

void namespaced_mixed_flow() {
    // A full frame every third frame, in the ADM namespace under coreMetadata.
    auto serial = reader();
    std::vector<FrameText> flow;
    for (unsigned k = 0; k < frames; ++k) {
        auto f = k % 3 == 0 ? full(k) : intermediate(k);
        f.namespaced = true;
        flow.push_back(f);
    }
    same(reference(), stream(*serial, flow));
}

void joins_and_resynchronises() {
    // Joining at an intermediate frame waits for a complete one.
    auto serial = reader();
    std::vector<FrameText> flow{intermediate(1), full(2)};
    for (unsigned k = 3; k < frames; ++k) flow.push_back(intermediate(k));
    std::vector<AdmSerialFrame> headers;
    auto joined = stream(*serial, flow, &headers);
    // Until a programme start is known, frame times count from time zero.
    CHECK(headers[0].status == AdmSerialStatus::waiting && headers[0].epoch == 7);
    CHECK(headers[0].header.start_sample == std::int64_t{36000} * rate + frame_samples);
    CHECK(headers[1].status == AdmSerialStatus::resynchronised && headers[1].epoch == 8);
    CHECK(headers[1].header.start_sample == 2 * frame_samples);
    CHECK(headers[2].status == AdmSerialStatus::presented && headers[2].epoch == 8);
    same(reference(2 * frame_samples), joined, 2 * frame_samples);

    // A lost frame drops the state until the next complete frame. The gap
    // starts a new epoch.
    auto lossy = reader();
    headers.clear();
    flow = {full(0), intermediate(1), intermediate(3), full(4), intermediate(5)};
    const auto recovered = stream(*lossy, flow, &headers);
    CHECK(headers[2].status == AdmSerialStatus::waiting && headers[2].epoch == 8);
    CHECK(headers[3].status == AdmSerialStatus::resynchronised && headers[3].epoch == 8);
    CHECK(headers[4].status == AdmSerialStatus::presented && headers[4].epoch == 8);
    same(reference(4 * frame_samples), recovered, 4 * frame_samples);

    // So does a counter that skips while time stays contiguous, and a new flow.
    auto skipped = reader();
    play(*skipped, 0, skipped->push(frame(full(0))));
    auto second = full(1);
    second.counter = 3;
    auto header = skipped->push(frame(second));
    CHECK(header.status == AdmSerialStatus::resynchronised && header.epoch == 8);
    play(*skipped, 1, header);
    auto third = frame({2, "intermediate", channel(1, {2}), false, {}, {}, 4});
    third.replace(third.find("0f3c2a7e"), 8, "1f3c2a7e");
    header = skipped->push(third);
    CHECK(header.status == AdmSerialStatus::waiting && header.epoch == 9);
}

void initialization_blocks() {
    // A full frame joined mid-ramp: the initialization blocks stand in for the
    // unknown predecessors, so the ramps match the whole file.
    auto serial = reader();
    auto start = full(3);
    start.afe = static_elements() + channel(1, {3}, initial_block(1, 2)) + channel(2, {3}, initial_block(2, 2));
    const auto joined = stream(*serial, {start, intermediate(4), intermediate(5)});
    same(reference(3 * frame_samples), joined, 3 * frame_samples);
    CHECK(serial->metadata()->axml->find("initializeBlock") == std::string::npos);

    // Continuous metadata ignores them: the real predecessors win.
    auto continuous = reader();
    std::vector<FrameText> all{full(0)};
    for (unsigned k = 1; k < frames; ++k) {
        auto f = intermediate(k);
        f.afe = channel(1, {k}, initial_block(1, 0)) + channel(2, {k}, initial_block(2, 0));
        all.push_back(f);
    }
    same(reference(), stream(*continuous, all));
}

void changes_and_expiry() {
    auto serial = reader();
    Render render(7);
    serial->push(frame(full(0)));
    play(*serial, 0, render);
    CHECK(serial->metadata()->elements.size() == 2);
    auto f = intermediate(1);
    f.afe = content(false) + channel(1, {1});
    f.changed = "<audioObjectIDRef status=\"expired\">AO_1002</audioObjectIDRef>"
                "<audioContentIDRef status=\"changed\">ACO_1001</audioContentIDRef>"
                "<audioTrackUIDRef status=\"expired\">ATU_00000002</audioTrackUIDRef>"
                "<audioChannelFormatIDRef status=\"extended\">AC_00031001</audioChannelFormatIDRef>";
    const auto header = serial->push(frame(f));
    CHECK(header.status == AdmSerialStatus::presented && header.header.changes.size() == 4);
    CHECK(header.header.changes[0].id == "AO_1002" &&
          header.header.changes[0].status == AdmSerialChangeStatus::expired);
    CHECK(header.header.changes[3].status == AdmSerialChangeStatus::extended);
    CHECK(serial->metadata()->elements.size() == 1);
    CHECK(serial->metadata()->elements[0].physical_track == 2u);
    play(*serial, 1, render);
}

std::string edit(const FrameText& f, std::string_view from, std::string_view to) {
    auto text = frame(f);
    const auto at = text.find(from);
    CHECK(at != std::string::npos);
    return text.replace(at, from.size(), to);
}

void consume(AdmSerialReader& serial) {
    while (serial.remaining()) {
        const auto scene = serial.read(pcm().data(), frame_samples);
        CHECK(scene && scene->data().info.sample_count);
    }
}

void snapshot_history() {
    // A replacement withdraws any lookahead omitted from the new snapshot.
    for (bool continuous : {false, true}) {
        auto serial = reader();
        if (continuous) {
            serial->push(frame({0, "full", static_elements() + channel(1, {0, 1, 2}) + channel(2, {0, 1, 2})}));
            consume(*serial);
        }
        serial->push(frame(full(1)));
        consume(*serial);
        serial->push(frame({2, "intermediate", "", false}));
        const auto scene = serial->read(pcm().data(), frame_samples);
        CHECK(scene && scene->data().elements.empty() && scene->data().planes.empty());
    }

    // An announced but unplayed block takes the new snapshot's initializer.
    for (bool old_initial : {false, true}) {
        auto serial = reader();
        auto first = full(0);
        first.afe = static_elements() + channel(1, {1}, old_initial ? initial_block(1, 0) : "") + channel(2, {0});
        serial->push(frame(first));
        const auto before = serial->read(pcm().data(), frame_samples);
        CHECK(before && before->data().elements.size() == 1);
        auto next = full(1);
        next.afe = static_elements() + channel(1, {1}, initial_block(1, 4)) + channel(2, {1});
        serial->push(frame(next));
        const auto scene = serial->read(pcm().data(), frame_samples);
        CHECK(scene && scene->data().elements.size() == 2);
        const auto& object = std::get<MonoObject>(scene->data().elements.front().content);
        const auto& motion = std::get<AdmRamp<AdmPolarState>>(object.initial);
        CHECK(motion.first.azimuth == 18 && motion.last.azimuth == -18);
    }

    // A single ramp spans two frame documents. Repeating the block with
    // another initialization value must preserve the original ramp.
    for (bool replace : {false, true}) {
        auto serial = reader();
        auto ramp = block(1, 1);
        ramp.replace(ramp.find(time(0, 1)), time(0, 1).size(), time(0, 0));
        ramp.replace(ramp.find(time(0, 1)), time(0, 1).size(), time(0, 2));
        for (unsigned k = 0; k < 2; ++k) {
            auto f = k && !replace ? intermediate(k) : full(k);
            f.afe = (f.with_transport ? static_elements() : "") +
                    channel(1, {}, initial_block(1, k ? 4 : 0) + ramp) + channel(2, {k});
            serial->push(frame(f));
            const auto scene = serial->read(pcm().data(), frame_samples);
            CHECK(scene && scene->data().elements.size() == 2);
            const auto& object = std::get<MonoObject>(scene->data().elements.front().content);
            const auto& motion = std::get<AdmRamp<AdmPolarState>>(object.initial);
            CHECK(motion.first.azimuth == -30 && motion.last.azimuth == -18);
        }
    }

    auto serial = reader();
    serial->push(frame(full(0)));
    consume(*serial);
    auto next = full(1);
    next.afe.replace(next.afe.find(time(10, 0)), time(10, 0).size(), time(10, 1));
    for (unsigned n : {1, 2}) {
        auto b = block(n, 1);
        b.replace(b.find(time(0, 1)), time(0, 1).size(), time(0, 0));
        next.afe.replace(next.afe.find(block(n, 1)), b.size(), b);
    }
    const auto header = serial->push(frame(next));
    CHECK(header.header.start_sample == 0 && header.epoch == 8);
    const auto scene = serial->read(pcm().data(), frame_samples);
    CHECK(scene && scene->data().elements.size() == 2);
    const auto& motion = std::get<AdmRamp<AdmPolarState>>(
        std::get<MonoObject>(scene->data().elements.front().content).initial);
    CHECK(motion.first.azimuth == -18);
}

void shared_channel_predecessor() {
    auto elements = static_elements();
    elements.insert(elements.find("audioObjectName=\"o2\""), "start=\"00:00:00.02000\" ");
    for (auto at = elements.find("AC_00031002"); at != std::string::npos; at = elements.find("AC_00031002"))
        elements.replace(at, 11, "AC_00031001");
    for (bool continuous : {false, true}) {
        auto serial = reader();
        if (continuous) {
            auto prior = frame({0, "full", elements + channel(1, {0})});
            prior.insert(prior.find("<jumpPosition") + 13, " interpolationLength=\"0.01000\"");
            serial->push(prior);
            consume(*serial);
        }
        serial->push(frame({1, "full", elements + channel(1, {1})}));
        const auto scene = serial->read(pcm().data(), frame_samples);
        CHECK(scene && scene->data().elements.size() == 1 && scene->data().planes.size() == 1);
        const auto& object = std::get<MonoObject>(scene->data().elements.front().content);
        const auto& motion = std::get<AdmRamp<AdmPolarState>>(object.initial);
        CHECK(motion.first.azimuth == (continuous ? -30 : -18) && motion.last.azimuth == -18);
        CHECK(scene->plane(object.signal)->samples.front() == pcm()[1]);
    }
}

void bounded_history() {
    AdmSerialOptions options;
    options.limits.max_compiled_blocks = 4;
    auto serial = reader(options);
    auto first = full(0);
    first.afe += "<audioObject audioObjectID=\"AO_1003\" audioObjectName=\"future\" start=\"00:01:00.00000\"/>";
    std::vector<FrameText> flow{first};
    for (unsigned k = 1; k < frames; ++k) flow.push_back(intermediate(k));
    same(reference(), stream(*serial, flow));

    auto start = full(1);
    start.afe = static_elements() + channel(1, {1}, initial_block(1, 0)) + channel(2, {1}, initial_block(2, 0));
    options.limits.max_axml_bytes = frame(start).size();
    auto joined = reader(options);
    joined->push(frame(start));
    consume(*joined);
    joined->push(frame(intermediate(2)));
    const auto after = joined->read(pcm().data(), frame_samples);
    CHECK(after && after->data().elements.size() == 2);

    // A later start on a real user of one channel delays that channel's
    // history window, preserving the delayed ramp and its predecessor.
    auto delayed = reader();
    first = full(0);
    first.afe.insert(first.afe.find("audioObjectName=\"o2\""), "start=\"00:00:00.04000\" ");
    for (unsigned k = 0; k < 4; ++k) {
        delayed->push(frame(k ? intermediate(k) : first));
        const auto scene = delayed->read(pcm().data(), frame_samples);
        CHECK(scene && scene->data().elements.size() == (k < 2 ? 1u : 2u));
        if (k == 3) {
            const auto& object = std::get<MonoObject>(scene->data().elements[1].content);
            const auto& motion = std::get<AdmRamp<AdmPolarState>>(object.initial);
            CHECK(motion.first.azimuth == 40 && motion.last.azimuth == 30);
        }
    }
}

void expired_mapping() {
    auto serial = reader();
    serial->push(frame(full(0)));
    consume(*serial);
    auto expire = intermediate(1);
    expire.afe = content(false) + channel(1, {1});
    expire.changed = "<audioObjectIDRef status=\"expired\">AO_1002</audioObjectIDRef>"
                     "<audioTrackUIDRef status=\"expired\">ATU_00000002</audioTrackUIDRef>";
    serial->push(frame(expire));
    consume(*serial);
    auto retained = intermediate(2);
    retained.with_transport = true;
    serial->push(frame(retained));
    CHECK(serial->metadata()->elements.size() == 1);
    consume(*serial);
    // A new mapping withdraws both the old track and its expiration.
    auto reduced = frame(intermediate(3));
    reduced.insert(reduced.find("</frameHeader>"),
                   "<transportTrackFormat transportID=\"TP_0001\"><audioTrack trackID=\"2\">"
                   "<audioTrackUIDRef>ATU_00000001</audioTrackUIDRef></audioTrack></transportTrackFormat>");
    serial->push(reduced);
    consume(*serial);
    auto stale = intermediate(4);
    stale.with_transport = true;
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml, [&] { serial->push(frame(stale)); });
}

void independent_clocks() {
    for (bool reset : {false, true}) {
        auto serial = reader();
        serial->push(frame(full(0)));
        consume(*serial);
        auto text = edit(intermediate(1), time(10, 1), time(0, 1));
        if (reset)
            serial->reset();
        else
            text.replace(text.find("0f3c2a7e"), 8, "1f3c2a7e");
        const auto h = serial->push(text);
        CHECK(h.status == AdmSerialStatus::waiting && h.epoch == 8 && h.header.start_sample == frame_samples);
        const auto scene = serial->read(pcm().data(), frame_samples);
        CHECK(scene && scene->data().elements.empty() && scene->data().info.start_sample == frame_samples);
    }
    auto serial = reader();
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml, [&] { serial->push("<frame"); });
    CHECK(serial->push(frame(full(0))).status == AdmSerialStatus::resynchronised);
}

void transport_selection() {
    AdmSerialOptions options;
    options.transport_id = "TP_0001";
    auto other = std::string(transport);
    other.replace(other.find("TP_0001"), 7, "TP_0002");
    other.replace(other.find("trackID=\"2\""), 11, "trackID=\"3\"");
    auto text = frame(full(0));
    text.insert(text.find("</frameHeader>"), other);
    auto serial = reader(options);
    CHECK(serial->push(text).header.transport_tracks);
    const auto scene = serial->read(pcm().data(), frame_samples);
    CHECK(scene && scene->plane(serial->metadata()->elements.at(0).signal)->samples[0] == pcm()[1]);
    auto duplicate = frame(full(0));
    duplicate.insert(duplicate.find("</frameHeader>"), transport);
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml, [&] { reader(options)->push(duplicate); });

    auto wait = frame(intermediate(1));
    wait.insert(wait.find("</frameHeader>"), other);
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml, [&] { reader(options)->push(wait); });
    wait.insert(wait.find("</frameHeader>"), transport);
    REJECTS(AdmErrorKind::unsupported, AdmStage::xml, [&] { reader()->push(wait); });
    const auto h = reader(options)->push(wait);
    CHECK(h.status == AdmSerialStatus::waiting && h.header.transport_tracks);
}

void validate_ids() {
    auto f = full(0);
    f.afe += "<audioObject audioObjectID=\"AO_1001\" audioObjectName=\"duplicate\"/>";
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml, [&] { reader()->push(frame(f)); });
    f = full(0);
    f.afe += channel(1, {1});
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml, [&] { reader()->push(frame(f)); });
    f = full(0);
    f.afe = static_elements() + channel(1, {0, 0}) + channel(2, {0});
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml, [&] { reader()->push(frame(f)); });
    for (const auto* bad : {"oops", "AB_00031002_00000001", "AB_00031001_0000000Z"})
        REJECTS(AdmErrorKind::invalid_data, AdmStage::xml,
                [&] { reader()->push(edit(full(0), "AB_00031001_00000001", bad)); });
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml,
            [&] { reader()->push(edit(intermediate(1), "AB_00031001_00000002", "oops")); });
    f = intermediate(1);
    f.changed = "<audioProgrammeIDRef status=\"expired\">AO_1002</audioProgrammeIDRef>";
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml, [&] { reader()->push(frame(f)); });
    REJECTS(AdmErrorKind::unsupported, AdmStage::xml,
            [&] { reader()->push(edit(full(0), "<frameHeader>", "<frameHeader unknown=\"1\">")); });
}

// The same frame with timeReference local: each block's rtime and duration
// become lstart and lduration from the frame start (BS.2125-1 A1.4.9). Block
// n of channel c starts n + delay frames after the programme start, where
// delay is that of channel 2's object. Table 18's three spellings alternate.
FrameText local(FrameText f, unsigned delay2 = 0) {
    static const std::regex timed(
        R"re(audioBlockFormatID="AB_0003100([12])_([0-9A-F]{8})" rtime="[^"]*" duration="[^"]*")re");
    std::string out;
    auto at = f.afe.cbegin();
    std::smatch m;
    unsigned n = 0;
    while (std::regex_search(at, f.afe.cend(), m, timed)) {
        out.append(at, m[0].first);
        const long long index = std::stoll(m[2].str(), nullptr, 16) - 1 + (m[1] == "2" ? delay2 : 0);
        const long long offset = (index - f.k) * static_cast<long long>(frame_samples);
        const auto magnitude = static_cast<unsigned long long>(offset < 0 ? -offset : offset);
        char lstart[48];
        if (n % 3 == 0)
            std::snprintf(lstart, sizeof lstart, "%s%lluS48000", offset < 0 ? "-" : "", magnitude);
        else
            std::snprintf(lstart, sizeof lstart, n % 3 == 1 ? "%s%02llu.%05llu" : "%s00:00:%02llu.%05llu",
                          offset < 0 ? "-" : "", magnitude / rate, magnitude % rate * 100000 / rate);
        out += "audioBlockFormatID=\"AB_0003100" + m[1].str() + "_" + m[2].str() + "\" lstart=\"" + lstart +
               "\" lduration=\"" + (n % 2 ? "960S48000" : "00.02000") + "\"";
        ++n;
        at = m[0].second;
    }
    out.append(at, f.afe.cend());
    f.afe = std::move(out);
    f.attributes += " timeReference=\"local\"";
    return f;
}

// Plays a flow and its local twin side by side. Frame headers apart from
// timeReference, the accumulated metadata (with rtime on the programme
// clock) and the rendered output must be the same.
Output twin(const std::vector<FrameText>& flow, unsigned delay2 = 0) {
    auto total = reader(), relative = reader();
    Render a(7), b(7);
    std::uint64_t epoch = 7;
    for (const auto& f : flow) {
        const auto x = total->push(frame(f));
        const auto y = relative->push(frame(local(f, delay2)));
        CHECK(x.header.time_reference == AdmSerialTimeReference::total);
        CHECK(y.header.time_reference == AdmSerialTimeReference::local);
        CHECK(x.status == y.status && x.epoch == y.epoch && x.header.start == y.header.start);
        CHECK(x.header.start_sample == y.header.start_sample && x.header.sample_count == y.header.sample_count);
        CHECK(!total->metadata() == !relative->metadata());
        if (total->metadata()) {
            const auto& axml = *relative->metadata()->axml;
            CHECK(*total->metadata()->axml == axml);
            CHECK(axml.find("lstart") == std::string::npos && axml.find("lduration") == std::string::npos);
        }
        if (x.epoch != epoch) {
            a.reset(epoch = x.epoch);
            b.reset(epoch);
        }
        play(*total, f.k, a);
        play(*relative, f.k, b);
    }
    CHECK(a.out.written == b.out.written);
    for (std::size_t c = 0; c < a.out.planes.size(); ++c) CHECK(a.out.planes[c] == b.out.planes[c]);
    CHECK(a.out.elements == b.out.elements);
    return std::move(b.out);
}

void local_time_reference() {
    // Frame 0 starts at the programme start, 10:00:00, and later frames 20 ms
    // apart. A frame offset applied twice would move every block by hours.
    std::vector<FrameText> flow;
    for (unsigned k = 0; k < frames; ++k) flow.push_back(full(k));
    same(reference(), twin(flow));
    flow = {full(0)};
    for (unsigned k = 1; k < frames; ++k) flow.push_back(intermediate(k));
    same(reference(), twin(flow));

    // Lookahead: lstart after the frame end, then empty frames.
    flow = {{0, "full", static_elements() + channel(1, {0, 1, 2}) + channel(2, {0, 1, 2})}};
    for (unsigned k = 1; k < 3; ++k) flow.push_back({k, "intermediate", "", false});
    for (unsigned k = 3; k < frames; ++k) flow.push_back(intermediate(k));
    same(reference(), twin(flow));

    // Each frame repeats the previous block with a negative lstart; the
    // repeat lands on the same programme time and replaces it in place.
    flow = {full(0)};
    for (unsigned k = 1; k < frames; ++k)
        flow.push_back({k, "intermediate", channel(1, {k - 1, k}) + channel(2, {k - 1, k}), false});
    same(reference(), twin(flow));

    // Joining late, losing a frame and resynchronising, and joining mid-ramp
    // with initialization blocks, under coreMetadata.
    flow = {intermediate(1), full(2)};
    for (unsigned k = 3; k < frames; ++k) flow.push_back(intermediate(k));
    same(reference(2 * frame_samples), twin(flow), 2 * frame_samples);
    flow = {full(0), intermediate(1), intermediate(3), full(4), intermediate(5)};
    same(reference(4 * frame_samples), twin(flow), 4 * frame_samples);
    auto start = full(3);
    start.afe = static_elements() + channel(1, {3}, initial_block(1, 2)) + channel(2, {3}, initial_block(2, 2));
    flow = {start, intermediate(4), intermediate(5)};
    for (auto& f : flow) f.namespaced = true;
    same(reference(3 * frame_samples), twin(flow), 3 * frame_samples);

    // An object starting 40 ms in: rtime counts from the object, lstart from
    // the frame. Its 40 ms ramp across frames 2 and 3 follows the object.
    auto first = full(0);
    first.afe.insert(first.afe.find("audioObjectName=\"o2\""), "start=\"00:00:00.04000\" ");
    flow = {first};
    for (unsigned k = 1; k < frames; ++k) flow.push_back(intermediate(k));
    const auto delayed = twin(flow, 2);
    CHECK(delayed.elements == 2);

    auto serial = reader();
    for (const auto& f : flow) {
        serial->push(frame(local(f, 2)));
        const auto scene = serial->read(pcm().data(), frame_samples);
        CHECK(scene && scene->data().elements.size() == (f.k < 2 ? 1u : 2u));
        if (f.k == 3) {
            const auto& object = std::get<MonoObject>(scene->data().elements[1].content);
            const auto& motion = std::get<AdmRamp<AdmPolarState>>(object.initial);
            CHECK(motion.first.azimuth == 40 && motion.last.azimuth == 30);
        }
    }
    // Blocks are kept on the programme clock, once.
    const auto& axml = *serial->metadata()->axml;
    CHECK(axml.find("rtime=\"00:00:00.10000\"") != std::string::npos);
    CHECK(axml.find("rtime=\"10:") == std::string::npos);

    // A new flow may change timeReference; reset() forgets the old one.
    serial = reader();
    play(*serial, 0, serial->push(frame(local(full(0)))));
    auto other = frame(full(1));
    other.replace(other.find("0f3c2a7e"), 8, "1f3c2a7e");
    CHECK(serial->push(other).status == AdmSerialStatus::resynchronised);
    consume(*serial);
    serial->reset();
    CHECK(serial->push(frame(local(full(2)))).status == AdmSerialStatus::resynchronised);
    consume(*serial);

    // Failures drop the state; a local flow then waits and resynchronises.
    serial = reader();
    play(*serial, 0, serial->push(frame(local(full(0)))));
    const auto failing = [&](AdmErrorKind kind, AdmStage stage, const std::string& text, int line) {
        rejects(kind, stage, [&] { serial->push(text); }, line);
        CHECK(!serial->metadata() && serial->remaining() == 0);
        auto header = serial->push(frame(local(intermediate(2))));
        CHECK(header.status == AdmSerialStatus::waiting);
        play(*serial, 2, header);
        header = serial->push(frame(local(full(3))));
        CHECK(header.status == AdmSerialStatus::resynchronised);
        play(*serial, 3, header);
    };
    const auto local_text = [](const FrameText& f, std::string_view from, std::string_view to) {
        auto text = frame(local(f));
        const auto at = text.find(from);
        CHECK(at != std::string::npos);
        return text.replace(at, from.size(), to);
    };
    const auto x = AdmErrorKind::invalid_data;
    failing(x, AdmStage::xml, local_text(full(1), "timeReference=\"local\"", "timeReference=\"relative\""),
            __LINE__);
    failing(x, AdmStage::xml, local_text(full(1), " lstart=", " rtime=\"00:00:00.02000\" lstart="), __LINE__);
    failing(x, AdmStage::xml, local_text(full(1), " lduration=\"", " duration=\"00:00:00.02000\" lduration=\""),
            __LINE__);
    auto stray = edit(full(1), " rtime=", " lstart=\"0S48000\" rtime=");
    stray.replace(stray.find("0f3c2a7e"), 8, "1f3c2a7e");
    failing(x, AdmStage::xml, stray, __LINE__);
    failing(x, AdmStage::xml, local_text(full(1), "lstart=\"0S48000\"", "lstart=\"0.02\""), __LINE__);
    auto initialised = full(1);
    initialised.afe = static_elements() + channel(1, {1}, initial_block(1, 0)) + channel(2, {1});
    failing(x, AdmStage::xml, local_text(initialised, "initializeBlock=\"1\"", "initializeBlock=\"1\" lduration=\"00.00000\""),
            __LINE__);
    // An lstart before the object's start, and a channel whose users start
    // at different times, which would need one rtime for each object.
    failing(x, AdmStage::timeline, frame(local(first, 0)), __LINE__);
    auto elements = static_elements();
    elements.insert(elements.find("audioObjectName=\"o2\""), "start=\"00:00:00.02000\" ");
    for (auto at = elements.find("AC_00031002"); at != std::string::npos; at = elements.find("AC_00031002"))
        elements.replace(at, 11, "AC_00031001");
    failing(AdmErrorKind::unsupported, AdmStage::timeline, frame(local({1, "full", elements + channel(1, {1})})),
            __LINE__);
    CHECK(reader()->push(frame({1, "full", elements + channel(1, {1})})).status == AdmSerialStatus::presented);
}

void local_rebinding() {
    auto delayed = full(0);
    delayed.afe.insert(delayed.afe.find("audioObjectName=\"o2\""), "start=\"00:00:00.04000\" ");
    for (bool new_flow : {false, true}) {
        auto serial = reader();
        serial->push(frame(local(delayed, 2)));
        consume(*serial);
        auto next = frame(local(full(1)));
        if (new_flow) next.replace(next.find("0f3c2a7e"), 8, "1f3c2a7e");
        const auto header = serial->push(next);
        CHECK(header.status == (new_flow ? AdmSerialStatus::resynchronised : AdmSerialStatus::presented));
        const auto scene = serial->read(pcm().data(), frame_samples);
        CHECK(scene && scene->data().elements.size() == 2 && scene->data().info.start_sample == frame_samples);
        const auto* o2 = scene->plane(serial->metadata()->elements.at(1).signal);
        CHECK(o2 && o2->samples[0] == pcm()[0]);
    }

    auto initial = full(1);
    initial.afe = static_elements() + channel(1, {1}, initial_block(1, 0)) + channel(2, {1});
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml, [&] {
        reader()->push(edit(local(initial), "initializeBlock=\"1\"", "initializeBlock=\"1\" rtime=\"00:00:00.00000\""));
    });
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml, [&] {
        reader()->push(edit(initial, "initializeBlock=\"1\"", "initializeBlock=\"1\" lstart=\"0S48000\""));
    });
}

void rejects_frames() {
    auto serial = reader();
    Render render(7);
    serial->push(frame(full(0)));
    // The previous PCM must be read first; misuse keeps the state.
    REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { serial->push(frame(intermediate(1))); });
    REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { (void)serial->read(pcm().data(), 0); });
    CHECK(serial->remaining() == frame_samples);
    play(*serial, 0, render);
    CHECK(!serial->read(pcm().data(), 1) && serial->remaining() == 0);
    CHECK(serial->push(frame(intermediate(1))).status == AdmSerialStatus::presented);
    play(*serial, 1, render);

    // Each failure drops the state, so the next intermediate frame waits.
    const auto failing = [&](AdmErrorKind kind, const std::string& text, int line) {
        rejects(kind, AdmStage::xml, [&] { serial->push(text); }, line);
        CHECK(!serial->metadata() && serial->remaining() == 0);
        auto header = serial->push(frame(intermediate(2)));
        CHECK(header.status == AdmSerialStatus::waiting);
        play(*serial, 2, header);
        header = serial->push(frame(full(3)));
        CHECK(header.status == AdmSerialStatus::resynchronised);
        play(*serial, 3, header);
    };
    // timeReference is fixed for a flow.
    auto local = full(2);
    local.attributes = " timeReference=\"local\"";
    failing(AdmErrorKind::invalid_data, frame(local), __LINE__);
    failing(AdmErrorKind::invalid_data, edit(full(2), "type=\"full\"", "type=\"divided\""), __LINE__);
    failing(AdmErrorKind::invalid_data, edit(full(2), "type=\"full\"", "type=\"partial\""), __LINE__);
    failing(AdmErrorKind::invalid_data, edit(full(2), "start=\"10:00:00.04000\"", "start=\"10:00:00.04001\""),
            __LINE__);
    failing(AdmErrorKind::invalid_data, edit(full(2), "trackID=\"2\"", "trackID=\"3\""), __LINE__);
    failing(AdmErrorKind::invalid_data, edit(full(2), "numIDs=\"2\"", "numIDs=\"3\""), __LINE__);
    failing(AdmErrorKind::invalid_data, edit(full(2), "FF_00000003", "FF_3"), __LINE__);
    failing(AdmErrorKind::invalid_data, edit(full(2), "audioBlockFormatID=\"AB_00031001_00000003\"", ""),
            __LINE__);
    failing(AdmErrorKind::unsupported,
            edit(full(2), "trackID=\"1\"", "trackID=\"1\" formatDefinition=\"DATA\""), __LINE__);
    failing(AdmErrorKind::unsupported, edit(full(2), "frameFormatID=", "frameRate=\"50\" frameFormatID="),
            __LINE__);
    auto renamed = edit(full(2), "<frame ", "<frames ");
    renamed.replace(renamed.find("</frame>"), 8, "</frames>");
    failing(AdmErrorKind::unsupported, renamed, __LINE__);
    failing(AdmErrorKind::invalid_data, edit(full(2), "</frame>", ""), __LINE__);
    auto bare = full(2);
    bare.with_transport = false;
    failing(AdmErrorKind::invalid_data, frame(bare), __LINE__);
    failing(AdmErrorKind::invalid_data,
            edit(full(2), "ATU_00000002</audioTrackUIDRef></audioTrack>", "ATU_00000009</audioTrackUIDRef></audioTrack>"),
            __LINE__);
    // The accumulated metadata reports errors at the document stages.
    failing(AdmErrorKind::invalid_data, edit(full(2), "<audioObjectIDRef>AO_1002", "<audioObjectIDRef>AO_1009"),
            __LINE__);
    rejects(AdmErrorKind::invalid_data, AdmStage::timeline,
            [&] { serial->push(edit(full(4), "rtime=\"00:00:00.08000\"", "rtime=\"00:00:00.07000\"")); }, __LINE__);
}

void options_and_limits() {
    REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader, [] { (void)AdmSerialReader::create({}); });
    AdmSerialOptions zero{.sample_rate = rate, .channels = 2};
    zero.limits.max_xml_nodes = 0;
    REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { (void)AdmSerialReader::create(zero); });

    // Each frame and the accumulated document obey the AXML byte limit.
    AdmSerialOptions small;
    small.limits.max_axml_bytes = frame(full(0)).size() - 1;
    REJECTS(AdmErrorKind::resource_limit, AdmStage::xml, [&] { reader(small)->push(frame(full(0))); });
    small.limits.max_axml_bytes = frame(full(0)).size();
    auto serial = reader(small);
    play(*serial, 0, serial->push(frame(full(0))));
    auto grown = intermediate(1);
    grown.afe = channel(1, {1, 2, 3}) + channel(2, {1, 2, 3});
    grown.afe += std::string(small.limits.max_axml_bytes - frame(grown).size() - 40, ' ');
    REJECTS(AdmErrorKind::resource_limit, AdmStage::xml, [&] { serial->push(frame(grown)); });

    // Two transports need a selection.
    auto two = full(0);
    two.with_transport = false;
    auto text = frame(two);
    auto second = std::string(transport);
    second.replace(second.find("TP_0001"), 7, "TP_0002");
    text.insert(text.find("</frameHeader>"), std::string(transport) + second);
    REJECTS(AdmErrorKind::unsupported, AdmStage::xml, [&] { reader()->push(text); });
    AdmSerialOptions chosen;
    chosen.transport_id = "TP_0002";
    CHECK(reader(chosen)->push(text).status == AdmSerialStatus::presented);
    chosen.transport_id = "TP_0003";
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml, [&] { reader(chosen)->push(text); });
    AdmSerialOptions programme;
    programme.programme_id = "APR_1002";
    REJECTS(AdmErrorKind::missing_programme, AdmStage::binding, [&] { reader(programme)->push(frame(full(0))); });

    // reset() forgets the flow and any unread PCM.
    serial = reader();
    serial->push(frame(full(0)));
    serial->reset();
    CHECK(serial->remaining() == 0 && !serial->metadata());
    const auto header = serial->push(frame(intermediate(1)));
    CHECK(header.status == AdmSerialStatus::waiting && header.epoch == 8);
}

// The same frame as divided chunks, laid out as in BS.2125-1 A2.3: chunk 1
// holds programmes, contents and objects, 2 the pack and stream formats, 3
// the track formats and UIDs, and the last chunk the channel formats with
// their blocks. Only the static chunks listed are sent, in that order, then
// the last one; the first document carries the transport.
std::vector<std::string> divided(const FrameText& f, const std::vector<unsigned>& statics, unsigned count = 4,
                                 std::string_view extra = {}) {
    std::vector<std::string> parts(count + 1);
    for (std::size_t at = 0; at < f.afe.size();) {
        const auto open = f.afe.find('<', at);
        if (open == std::string::npos) break;
        const auto name_end = f.afe.find_first_of(" />", open + 1);
        const auto name = f.afe.substr(open + 1, name_end - open - 1);
        const auto tag_end = f.afe.find('>', open);
        const auto end = f.afe[tag_end - 1] == '/' ? tag_end + 1
                                                   : f.afe.find("</" + name + ">", open) + name.size() + 3;
        unsigned index = count;
        if (count > 2 && (name == "audioPackFormat" || name == "audioStreamFormat")) index = 2;
        else if (count > 3 && (name == "audioTrackFormat" || name == "audioTrackUID")) index = 3;
        else if (name != "audioChannelFormat") index = 1;
        parts[index] += f.afe.substr(open, end - open);
        at = end;
    }
    std::vector<std::string> docs;
    auto order = statics;
    order.push_back(count);
    for (const auto index : order) {
        auto c = f;
        c.type = "divided";
        c.afe = parts[index];
        c.with_transport = docs.empty() && f.with_transport;
        c.chunk = index;
        c.attributes += " numMetadataChunks=\"" + std::to_string(count) + "\"" + std::string(extra);
        docs.push_back(frame(c));
    }
    return docs;
}

// A2.3's rotation: the first frame carries every chunk, then one static chunk
// in turn with the dynamic chunk.
std::vector<unsigned> rotation(unsigned k, unsigned count = 4) {
    if (k == 0) {
        std::vector<unsigned> all;
        for (unsigned i = 1; i < count; ++i) all.push_back(i);
        return all;
    }
    return {(k - 1) % (count - 1) + 1};
}

void file_binding() {
    using adm_detail::ChnaEntry;
    using adm_detail::SerialDelivery;
    // The third asset uses definitions outside the current snapshots.
    const std::vector<ChnaEntry> tracks{{2, "ATU_00000001", "AC_00031001_00", "AP_00031001", 4},
                                        {1, "ATU_00000002", "AC_00031002_00", "AP_00031002", 7},
                                        {1, "ATU_00000003", "AC_00031003_00", "AP_00031003", 9}};
    const auto open = [](std::span<const ChnaEntry> chna, std::vector<std::string> choices = {}) {
        return SerialDelivery::for_file({.epoch = 7}, {rate, 2, 24, total, false, 16}, chna, std::move(choices));
    };
    auto first = full(0);
    first.with_transport = false;
    const auto document = edit(first, "<audioTrackUID UID=",
                               R"(<audioTrackUID sampleRate="48000" bitDepth="16" UID=)");
    auto serial = open(tracks);
    CHECK(!serial->push(document).header.transport_tracks);
    const auto initial = serial->metadata();
    CHECK(initial->source_frames == total && initial->readable_frames == total && !initial->floating_point);
    CHECK(initial->bits_per_sample == 24 && initial->valid_bits_per_sample == 16);
    CHECK(initial->elements.at(0).physical_track == 2 && initial->elements.at(0).chna_row == 4);
    CHECK(initial->elements.at(1).physical_track == 1 && initial->elements.at(1).chna_row == 7);

    // A metadata-only replay ends partway through a ramp. Compare the
    // remaining audio, including divided frames, with a static ADM seek.
    constexpr auto start = frame_samples + 137;
    SerialDelivery::skip(*serial, frame_samples);
    serial->push(frame(intermediate(1)));
    SerialDelivery::skip(*serial, start - frame_samples);
    Render render(7);
    const auto scene = serial->read(pcm().data() + 2 * start, frame_samples);
    CHECK(scene && scene->data().info.start_sample == start && serial->remaining() == 0);
    const auto* plane = scene->plane(initial->elements.at(0).signal);
    CHECK(plane && plane->samples.front() == pcm()[2 * start + 1]);
    render.add(*scene);
    serial->push(frame(full(2)));
    CHECK(serial->metadata()->elements.at(0).chna_row == 4);
    play(*serial, 2, render);
    for (unsigned k = 3; k < frames; ++k) {
        auto f = full(k);
        f.with_transport = false;
        for (const auto& doc : divided(f, rotation(k - 3)))
            serial->push(doc);
        CHECK(serial->metadata()->elements.at(0).chna_row == 4);
        play(*serial, k, render);
    }
    same(reference(start), render.out, start);

    // A dropped interval loses its active graph. An earlier snapshot
    // remains valid and the next full frame reuses the same source format.
    serial->reset();
    CHECK(serial->push(frame(intermediate(1))).status == AdmSerialStatus::waiting);
    CHECK(!serial->metadata() && initial->elements.at(1).chna_row == 7);
    SerialDelivery::skip(*serial, serial->remaining());
    CHECK(serial->push(document).status == AdmSerialStatus::resynchronised);
    CHECK(serial->metadata()->valid_bits_per_sample == 16);

    // A dangling reference must stay unresolved after its UID expires.
    SerialDelivery::skip(*serial, frame_samples);
    auto expire = intermediate(1);
    expire.changed = R"(<audioTrackUIDRef status="expired">ATU_00000001</audioTrackUIDRef>)";
    REJECTS(AdmErrorKind::invalid_data, AdmStage::xml, [&] { serial->push(frame(expire)); });
    CHECK(!serial->metadata() && !serial->remaining());
    const auto withdrawn = edit(first, "</frameHeader>",
                                R"(<transportTrackFormat transportID="TP_0001"/></frameHeader>)");
    REJECTS(AdmErrorKind::invalid_data, AdmStage::binding, [&] { serial->push(withdrawn); });

    const auto with_transport = edit(full(0), "<audioTrackUID UID=", R"(<audioTrackUID bitDepth="24" UID=)");
    auto only_transport = open({});
    only_transport->push(with_transport);
    CHECK(!only_transport->metadata()->elements.at(0).chna_row);
    CHECK(only_transport->metadata()->elements.at(0).physical_track == 2);
    REJECTS(AdmErrorKind::invalid_data, AdmStage::binding, [&] { reader()->push(with_transport); });
    auto live = reader();
    live->push(frame(full(0)));
    CHECK(live->metadata()->xml_carrier == AdmXmlCarrier::serial && live->metadata()->floating_point);
    CHECK(live->metadata()->elements.at(0).chna_row == 1);

    for (const auto field : {R"(sampleRate="44100")", R"(bitDepth="32")"}) {
        const auto wrong = edit(first, "<audioTrackUID UID=", std::string("<audioTrackUID ") + field + " UID=");
        const auto error = REJECTS(AdmErrorKind::invalid_data, AdmStage::binding, [&] { open(tracks)->push(wrong); });
        CHECK(error.chna_row == 4);
    }
    auto conflict = tracks;
    conflict[0].track_index = 1;
    CHECK(REJECTS(AdmErrorKind::invalid_data, AdmStage::binding,
                  [&] { open(conflict)->push(with_transport); }).chna_row == 4);
    conflict = tracks;
    conflict[1].pack_ref = "AP_00031001";
    CHECK(REJECTS(AdmErrorKind::invalid_data, AdmStage::xml,
                  [&] { open(conflict)->push(with_transport); }).chna_row == 7);
    REJECTS(AdmErrorKind::invalid_data, AdmStage::binding,
            [&] { open(std::span(tracks).first(1))->push(with_transport); });

    const auto group = edit(first, "</audioObject>",
                            "<audioComplementaryObjectIDRef>AO_1002</audioComplementaryObjectIDRef></audioObject>");
    auto alternative = open(tracks, {"AO_1002"});
    alternative->push(group);
    SerialDelivery::skip(*alternative, frame_samples);
    auto ramp = block(2, 1);
    ramp.insert(ramp.find("</audioBlockFormat>"), "<gain>0.375</gain>");
    alternative->push(frame({1, "intermediate", channel(2, {}, ramp), false}));
    CHECK(alternative->metadata()->complementary_groups.at(0).selected == "AO_1002");
    const auto chosen = alternative->read(pcm().data() + 2 * frame_samples, 1);
    CHECK(chosen && chosen->data().planes.size() == 1);
    CHECK(chosen->data().planes[0].samples[0] == pcm()[2 * frame_samples]);
    const auto& object = std::get<MonoObject>(chosen->data().elements.at(0).content);
    const auto& motion = std::get<AdmPolarRamp>(object.initial);
    CHECK(motion.first.azimuth == 40 && motion.last.azimuth == 30);
    CHECK(motion.first.gain == 1 && motion.last.gain == 0.375);
}

void file_catalogue() {
    using adm_detail::SerialDelivery;
    const auto open = [](std::optional<std::string> programme = {}) {
        return SerialDelivery::for_file({.programme_id = std::move(programme)}, {rate, 2, 16, total}, {}, {});
    };
    // The default programme contains a head-locked object. The programme
    // listed first uses only the other object and can be presented.
    auto f = local(full(0));
    f.afe.insert(f.afe.find("</audioObject>"), "<headLocked>1</headLocked>");
    f.afe.insert(0, R"(<audioProgramme audioProgrammeID="APR_1002" audioProgrammeName="Second" start="10:00:00.00000">)"
                    "<audioContentIDRef>ACO_1002</audioContentIDRef></audioProgramme>"
                    R"(<audioContent audioContentID="ACO_1002" audioContentName="c2">)"
                    "<audioObjectIDRef>AO_1002</audioObjectIDRef></audioContent>");
    REJECTS(AdmErrorKind::unsupported, AdmStage::binding, [&] { open()->push(frame(f)); });
    CHECK(open("APR_1002")->push(frame(f)).status == AdmSerialStatus::presented);
    for (const auto& docs : {std::vector{frame(f)}, divided(f, rotation(0))}) {
        auto serial = open();
        for (std::size_t i = 0; i + 1 < docs.size(); ++i)
            CHECK(!SerialDelivery::catalogue(*serial, docs[i]));
        const auto catalogue = SerialDelivery::catalogue(*serial, docs.back());
        CHECK(catalogue && catalogue->default_programme == "APR_1001" && catalogue->programmes.size() == 2);
        CHECK(catalogue->programmes.front().id == "APR_1002" && catalogue->programmes.back().id == "APR_1001");
        CHECK(catalogue->source_frames == total && catalogue->bits_per_sample == 16);
        CHECK(!serial->metadata() && !serial->remaining());
    }

    // A live join can abandon an incomplete first frame. A file must
    // account for every static chunk, including those before the first PCM.
    auto orphan = full(0);
    orphan.counter = 9;
    const auto part = divided(orphan, {1}).front();
    auto serial = open();
    CHECK(serial->push(part).status == AdmSerialStatus::partial);
    REJECTS(AdmErrorKind::invalid_data, AdmStage::timeline, [&] { serial->push(frame(full(0))); });
    auto live = reader();
    CHECK(live->push(part).status == AdmSerialStatus::partial);
    CHECK(live->push(frame(full(0))).status == AdmSerialStatus::presented);
}

struct Step {
    unsigned k;
    std::string reference;          // A frame for the reference reader, if any.
    std::vector<std::string> chunks; // The same frame as divided chunks.
};

// Plays a flow of complete or intermediate frames and the same content as
// divided chunks side by side. Static chunks return partial without PCM; the
// last chunk must match the reference frame's status, epoch, sample range,
// accumulated AXML and rendered output.
Output twin_divided(const std::vector<Step>& steps, std::vector<AdmSerialFrame>* headers = {}) {
    auto whole = reader(), chunked = reader();
    Render a(7), b(7);
    std::uint64_t epoch = 7, last = 7;
    for (const auto& step : steps) {
        const auto x = whole->push(step.reference);
        AdmSerialFrame y;
        for (std::size_t i = 0; i < step.chunks.size(); ++i) {
            const auto before = chunked->metadata();
            y = chunked->push(step.chunks[i]);
            if (i + 1 == step.chunks.size()) break;
            CHECK(y.status == AdmSerialStatus::partial && y.header.type == AdmSerialFrameType::divided);
            CHECK(y.epoch == last && y.header.sample_count == 0 && chunked->remaining() == 0);
            CHECK(!chunked->read(pcm().data(), frame_samples) && chunked->metadata() == before);
        }
        CHECK(y.header.type != AdmSerialFrameType::divided || y.header.chunk == y.header.chunk_count);
        CHECK(x.status == y.status && x.epoch == y.epoch && x.header.start == y.header.start);
        CHECK(x.header.start_sample == y.header.start_sample && x.header.sample_count == y.header.sample_count);
        CHECK(!whole->metadata() == !chunked->metadata());
        if (whole->metadata()) CHECK(*whole->metadata()->axml == *chunked->metadata()->axml);
        if (headers) headers->push_back(y);
        last = y.epoch;
        if (x.epoch != epoch) {
            a.reset(epoch = x.epoch);
            b.reset(epoch);
        }
        play(*whole, step.k, a);
        play(*chunked, step.k, b);
    }
    CHECK(a.out.written == b.out.written);
    for (std::size_t c = 0; c < a.out.planes.size(); ++c) CHECK(a.out.planes[c] == b.out.planes[c]);
    CHECK(a.out.elements == b.out.elements);
    return std::move(b.out);
}

Step pair(const FrameText& reference, const std::vector<unsigned>& statics) {
    return {reference.k, frame(reference), divided(reference, statics)};
}

void divided_frames() {
    // A2.3's flow against the same frames sent whole.
    std::vector<Step> steps;
    for (unsigned k = 0; k < frames; ++k) steps.push_back(pair(full(k), rotation(k)));
    std::vector<AdmSerialFrame> headers;
    same(reference(), twin_divided(steps, &headers));
    for (unsigned k = 0; k < frames; ++k) {
        const auto& h = headers[k];
        CHECK(h.status == AdmSerialStatus::presented && h.epoch == 7 && h.header.counter == k + 1);
        CHECK(h.header.chunk == 4u && h.header.chunk_count == 4 && !h.header.transport_tracks);
    }

    // Two chunks: every static element in chunk 1, sent once.
    steps.clear();
    for (unsigned k = 0; k < frames; ++k) {
        auto f = full(k);
        steps.push_back({k, frame(f), divided(f, k == 0 ? std::vector<unsigned>{1} : std::vector<unsigned>{}, 2)});
    }
    same(reference(), twin_divided(steps));

    // A complete frame stands in for the static chunks not yet received;
    // later chunks then replace it.
    steps = {{0, frame(full(0)), {frame(full(0))}}};
    for (unsigned k = 1; k < frames; ++k) steps.push_back(pair(full(k), rotation(k)));
    same(reference(), twin_divided(steps));
    steps = {{0, frame(full(0)), {frame(full(0))}}, {1, frame(intermediate(1)), {frame(intermediate(1))}}};
    for (unsigned k = 2; k < frames; ++k) steps.push_back(pair(full(k), rotation(k)));
    same(reference(), twin_divided(steps));

    // Joining late waits until every static chunk has arrived; the whole
    // flow's counterpart waits on intermediate frames.
    steps = {{2, frame(intermediate(2)), divided(full(2), rotation(2))},
             {3, frame(intermediate(3)), divided(full(3), rotation(3))}};
    for (unsigned k = 4; k < frames; ++k) steps.push_back(pair(full(k), rotation(k)));
    headers.clear();
    auto joined = twin_divided(steps, &headers);
    same(reference(4 * frame_samples), joined, 4 * frame_samples);
    CHECK(headers[0].status == AdmSerialStatus::waiting && headers[1].status == AdmSerialStatus::waiting);
    CHECK(headers[2].status == AdmSerialStatus::resynchronised && headers[2].epoch == 8);
    CHECK(headers[3].status == AdmSerialStatus::presented);

    // A lost frame, or a lost last chunk, drops the kept chunks. The flow
    // waits for a full set again and resynchronises mid-ramp with
    // initialization blocks.
    auto mid = full(5);
    mid.afe = static_elements() + channel(1, {5}, initial_block(1, 4)) + channel(2, {5}, initial_block(2, 4));
    for (bool partial_loss : {false, true}) {
        steps = {pair(full(0), rotation(0)), pair(full(1), rotation(1))};
        if (partial_loss) steps.push_back({2, frame(full(2)), {divided(full(2), rotation(2)).front()}});
        auto tail = std::vector<Step>{{3, frame(intermediate(3)), divided(full(3), rotation(3))},
                                      {4, frame(intermediate(4)), divided(full(4), rotation(4))},
                                      pair(mid, rotation(5))};
        if (partial_loss) {
            // The reference reader sees frame 2 whole: compare from frame 3.
            auto whole = reader(), chunked = reader();
            for (const auto& step : steps) {
                for (const auto& doc : step.chunks) chunked->push(doc);
                consume(*chunked);
            }
            for (const auto& step : tail) {
                AdmSerialFrame h;
                for (const auto& doc : step.chunks) h = chunked->push(doc);
                CHECK(h.status == (step.k == 5 ? AdmSerialStatus::resynchronised : AdmSerialStatus::waiting));
                CHECK(h.epoch == 8);
                consume(*chunked);
            }
            continue;
        }
        steps.insert(steps.end(), tail.begin(), tail.end());
        headers.clear();
        const auto recovered = twin_divided(steps, &headers);
        same(reference(5 * frame_samples), recovered, 5 * frame_samples);
        CHECK(headers[2].status == AdmSerialStatus::waiting && headers[2].epoch == 8);
        CHECK(headers[4].status == AdmSerialStatus::resynchronised && headers[4].epoch == 8);
    }

    // A static chunk lost while joining keeps the flow waiting until it
    // returns: chunk 3 of frame 3 is missing, so frames 4 and 5 still wait.
    steps = {{2, frame(intermediate(2)), divided(full(2), rotation(2))},
             {3, frame(intermediate(3)), divided(full(3), {})}};
    for (unsigned k = 4; k < frames; ++k) steps.push_back({k, frame(intermediate(k)), divided(full(k), rotation(k))});
    headers.clear();
    twin_divided(steps, &headers);
    for (const auto& h : headers) CHECK(h.status == AdmSerialStatus::waiting);

    // timeReference local: the dynamic chunk's lstart counts from its frame.
    steps.clear();
    for (unsigned k = 0; k < frames; ++k) steps.push_back(pair(local(full(k)), rotation(k)));
    same(reference(), twin_divided(steps));

    // A static chunk takes effect in the frame that carries it. Chunk 1
    // returns in frame 4 without object 2, which then leaves the scene.
    const auto without = [](unsigned k) {
        auto f = full(k);
        const auto from = f.afe.find("<audioObject audioObjectID=\"AO_1002\"");
        f.afe.erase(from, f.afe.find("</audioObject>", from) + 14 - from);
        f.afe.replace(f.afe.find(content()), content().size(), content(false));
        return f;
    };
    // While chunks 2 and 3 still come from the whole frame, chunk 1 can
    // replace its own previous content, including withdrawing object 2.
    twin_divided({{0, frame(full(0)), {frame(full(0))}}, pair(full(1), {1}),
                  pair(without(2), {1}), pair(without(3), {2}), pair(without(4), {3})});
    steps.clear();
    for (unsigned k = 0; k < frames; ++k) steps.push_back(pair(k < 4 ? full(k) : without(k), rotation(k)));
    auto whole = reader(), chunked = reader();
    for (const auto& step : steps) {
        AdmSerialFrame h;
        for (const auto& doc : step.chunks) h = chunked->push(doc);
        whole->push(step.reference);
        CHECK(*whole->metadata()->axml == *chunked->metadata()->axml);
        CHECK(chunked->metadata()->elements.size() == (step.k < 4 ? 2u : 1u));
        CHECK((chunked->metadata()->axml->find("AO_1002") == std::string::npos) == (step.k >= 4));
        consume(*whole);
        consume(*chunked);
    }

    // Header fields, and reset() and a new flow forget the kept chunks.
    auto serial = reader();
    auto first = divided(full(0), rotation(0), 4, " countToSameChunk=\"3\"");
    first[0].insert(first[0].find("</frameFormat>"), "<chunkAdmElement>audioProgramme</chunkAdmElement>"
                                                     "<chunkAdmElement> audioObject </chunkAdmElement>");
    const auto h = serial->push(first[0]);
    CHECK(h.status == AdmSerialStatus::partial && h.header.chunk == 1u && h.header.chunk_count == 4);
    CHECK(h.header.count_to_same_chunk == 3u && h.header.frame_format_id == "FF_00000001_01");
    CHECK((h.header.chunk_elements == std::vector<std::string>{"audioProgramme", "audioObject"}));
    CHECK(h.header.counter == 1 && h.header.transport_tracks && h.header.start == "10:00:00.00000");
    for (std::size_t i = 1; i < first.size(); ++i) serial->push(first[i]);
    consume(*serial);
    serial->reset();
    auto next = divided(full(1), rotation(1));
    CHECK(serial->push(next[0]).status == AdmSerialStatus::partial);
    const auto wait = serial->push(next[1]);
    CHECK(wait.status == AdmSerialStatus::waiting && wait.epoch == 8);
    consume(*serial);
    auto other = divided(full(2), rotation(0));
    for (auto& doc : other) doc.replace(doc.find("0f3c2a7e"), 8, "1f3c2a7e");
    AdmSerialFrame last;
    for (const auto& doc : other) last = serial->push(doc);
    CHECK(last.status == AdmSerialStatus::resynchronised && last.epoch == 9);
}

void scheduled_chunks() {
    // Chunk 1 is refreshed on time, without another schedule. Chunk 2 is
    // due at frame 3. Chunk 3 is only sent once and stays valid throughout.
    auto first = divided(full(0), rotation(0));
    first[0].insert(first[0].find(" numMetadataChunks"), " countToSameChunk=\"1\"");
    first[1].insert(first[1].find(" numMetadataChunks"), " countToSameChunk=\"2\"");
    auto returned = full(3);
    returned.with_transport = false;
    auto serial = reader();
    Render render(7);
    const auto submit = [&](unsigned k, const std::vector<std::string>& docs, AdmSerialStatus status) {
        const auto previous = serial->metadata();
        for (std::size_t i = 0; i + 1 < docs.size(); ++i) {
            CHECK(serial->push(docs[i]).status == AdmSerialStatus::partial);
            CHECK(serial->metadata() == previous && !serial->remaining());
        }
        const auto h = serial->push(docs.back());
        CHECK(h.status == status && h.epoch == (k < 2 ? 7 : 8));
        CHECK(h.header.start_sample == k * frame_samples && serial->remaining() == frame_samples);
        CHECK(bool(serial->metadata()) == (status != AdmSerialStatus::waiting));
        if (k == 2) render.reset(h.epoch);
        play(*serial, k, render);
    };
    submit(0, first, AdmSerialStatus::presented);
    submit(1, divided(full(1), {1}), AdmSerialStatus::presented);
    // The mapping on chunk 1 precedes the missing chunk. It cannot
    // establish the track assignments after that gap.
    submit(2, divided(full(2), {1}), AdmSerialStatus::waiting);
    submit(3, divided(returned, {2}), AdmSerialStatus::waiting);
    submit(4, divided(full(4), {}), AdmSerialStatus::resynchronised);
    submit(5, divided(full(5), {}), AdmSerialStatus::presented);
    auto expected = reference();
    for (auto& plane : expected.planes)
        std::fill(plane.begin() + 2 * frame_samples, plane.begin() + 4 * frame_samples, 0.0f);
    same(expected, render.out);
}

void interrupted_divided_frame() {
    auto serial = reader();
    serial->push(frame(full(0)));
    consume(*serial);
    auto docs = divided(full(1), {1}, 2);
    docs[0].replace(docs[0].find("0f3c2a7e"), 8, "1f3c2a7e");
    CHECK(serial->push(docs[0]).status == AdmSerialStatus::partial);
    // The last chunk matches the old flow's next frame but must never use
    // the intervening flow's static objects or track assignment.
    const auto gap = serial->push(docs[1]);
    CHECK(gap.status == AdmSerialStatus::waiting && gap.epoch == 8 && !serial->metadata());
    const auto scene = serial->read(pcm().data(), frame_samples);
    CHECK(scene && scene->data().elements.empty() && scene->data().planes.empty());
    docs = divided(full(2), {1}, 2);
    CHECK(serial->push(docs[0]).status == AdmSerialStatus::partial);
    CHECK(serial->push(docs[1]).status == AdmSerialStatus::resynchronised);
    CHECK(serial->read(pcm().data(), frame_samples)->data().elements.size() == 2);
}

void divided_failures() {
    // Each failure drops the kept chunks: the next divided frame waits, and a
    // frame with every chunk resynchronises.
    auto serial = reader();
    for (const auto& doc : divided(full(0), rotation(0))) serial->push(doc);
    consume(*serial);
    const auto failing = [&](AdmErrorKind kind, const std::vector<std::string>& docs, int line) {
        for (std::size_t i = 0; i + 1 < docs.size(); ++i) {
            serial->push(docs[i]);
            consume(*serial);
        }
        rejects(kind, AdmStage::xml, [&] { serial->push(docs.back()); }, line);
        CHECK(!serial->metadata() && serial->remaining() == 0);
        AdmSerialFrame header;
        for (const auto& doc : divided(full(2), rotation(2))) header = serial->push(doc);
        CHECK(header.status == AdmSerialStatus::waiting);
        play(*serial, 2, header);
        for (const auto& doc : divided(full(3), rotation(0))) header = serial->push(doc);
        CHECK(header.status == AdmSerialStatus::resynchronised);
        play(*serial, 3, header);
    };
    const auto x = AdmErrorKind::invalid_data;
    const auto one = divided(full(1), {1, 2, 3});
    const auto change = [](std::string doc, std::string_view from, std::string_view to) {
        const auto at = doc.find(from);
        CHECK(at != std::string::npos);
        return doc.replace(at, from.size(), to);
    };
    // Repeated, out of order, after the last chunk, beyond numMetadataChunks.
    failing(x, {one[0], one[0]}, __LINE__);
    failing(x, {one[0], frame(full(1))}, __LINE__);
    failing(x, {one[1], one[0]}, __LINE__);
    failing(x, {one[0], one[3], one[1]}, __LINE__);
    failing(x, {change(one[3], "FF_00000002_04", "FF_00000002_05")}, __LINE__);
    failing(x, {change(one[0], "FF_00000002_01", "FF_00000002_00")}, __LINE__);
    failing(x, {change(one[0], "FF_00000002_01", "FF_00000002")}, __LINE__);
    failing(x, {edit(full(1), "FF_00000002", "FF_00000002_01")}, __LINE__);
    // numMetadataChunks: missing, too small, on another type, or changing
    // within a frame or a flow; countToFull and countToSameChunk="0".
    failing(x, {change(one[0], " numMetadataChunks=\"4\"", "")}, __LINE__);
    failing(x, {change(one[0], "numMetadataChunks=\"4\"", "numMetadataChunks=\"1\"")}, __LINE__);
    failing(x, {edit(full(1), "type=\"full\"", "type=\"full\" numMetadataChunks=\"4\"")}, __LINE__);
    failing(x, {one[0], change(one[3], "numMetadataChunks=\"4\"", "numMetadataChunks=\"5\"")}, __LINE__);
    // Each failure ends with frame 3 presented; frame 4 would continue it.
    failing(x, {divided(full(4), {1, 2}, 3).front()}, __LINE__);
    failing(x, {change(one[0], "type=\"divided\"", "type=\"divided\" countToFull=\"1\"")}, __LINE__);
    failing(x, {change(one[0], "type=\"divided\"", "type=\"divided\" countToSameChunk=\"0\"")}, __LINE__);
    // Chunks of one frame disagree on the start or the time reference.
    failing(x, {one[0], change(one[1], "start=\"10:00:00.02000\"", "start=\"10:00:00.04000\"")}, __LINE__);
    failing(x, {one[0], change(one[1], "type=\"divided\"", "type=\"divided\" timeReference=\"local\"")}, __LINE__);
    // An element in two chunks, a bad chunkAdmElement, and no transport.
    auto twice = one;
    twice[1].insert(twice[1].find("</audioFormatExtended>"),
                    twice[0].substr(twice[0].find("<audioProgramme "),
                                    twice[0].find("</audioProgramme>") + 17 - twice[0].find("<audioProgramme ")));
    failing(x, twice, __LINE__);
    failing(x, {change(one[0], "</frameFormat>", "<chunkAdmElement>audioThing</chunkAdmElement></frameFormat>")},
            __LINE__);
    failing(AdmErrorKind::unsupported,
            {edit(full(1), "</frameFormat>", "<chunkAdmElement>audioObject</chunkAdmElement></frameFormat>")},
            __LINE__);
    auto bare = full(1);
    bare.with_transport = false;
    failing(x, divided(bare, {1, 2, 3}), __LINE__);
    // Blocks timed from their own frame cannot be kept in a static chunk.
    auto timed = divided(local(full(1)), {1, 2, 3});
    timed[0].insert(timed[0].find("</audioFormatExtended>"),
                    local({1, "full", channel(1, {1})}).afe);
    serial = reader();
    for (const auto& doc : divided(local(full(0)), rotation(0))) serial->push(doc);
    consume(*serial);
    rejects(AdmErrorKind::unsupported, AdmStage::xml, [&] { serial->push(timed[0]); }, __LINE__);

    // Kept chunks share the AXML byte budget with each frame.
    const auto docs = divided(full(0), rotation(0));
    AdmSerialOptions small;
    small.limits.max_axml_bytes = docs[0].size() + docs[1].size() + docs[2].size() - 1;
    serial = reader(small);
    serial->push(docs[0]);
    serial->push(docs[1]);
    rejects(AdmErrorKind::resource_limit, AdmStage::xml, [&] { serial->push(docs[2]); }, __LINE__);
    small.limits.max_axml_bytes = frame(full(1)).size();
    serial = reader(small);
    CHECK(serial->push(frame(full(1))).status == AdmSerialStatus::presented);
}

// The receive side of a transport. The media clock sits 1500 samples short of
// a 32-bit wrap at frame 0, and 16-bit sequence numbers wrap after six.
constexpr std::uint64_t media_origin = (std::uint64_t{1} << 32) - 1500;

struct Piece {
    std::uint64_t sequence, timestamp;
    bool first, last;
    std::string payload;
};

struct Sent {
    std::string document;
    std::uint64_t timestamp; // Unwrapped media time.
};

// Splits each document into fragments of at most size bytes, numbered on.
std::vector<Piece> pieces(const std::vector<Sent>& docs, std::uint64_t sequence, std::size_t size) {
    std::vector<Piece> out;
    for (const auto& [text, timestamp] : docs)
        for (std::size_t at = 0; at < text.size(); at += size)
            out.push_back({sequence++, timestamp, at == 0, at + size >= text.size(), text.substr(at, size)});
    return out;
}

Sent sent(const std::string& document, unsigned k, std::int64_t shift = 0) {
    return {document, media_origin + std::uint64_t{k} * frame_samples + static_cast<std::uint64_t>(shift)};
}

// One scene frame, for comparing two paths into the reader exactly.
struct Scene {
    std::uint64_t epoch;
    std::int64_t start;
    std::uint32_t count;
    std::size_t elements;
    std::vector<std::vector<float>> planes;
    bool operator==(const Scene&) const = default;
};

void read_pcm(AdmSerialReader& serial, const float* pcm_start, Render& render, std::vector<Scene>& scenes) {
    std::uint32_t chunk = 397;
    while (auto scene = serial.read(pcm_start, chunk)) {
        const auto& data = scene->data();
        std::vector<std::vector<float>> planes;
        for (const auto& plane : data.planes) planes.push_back(plane.samples);
        scenes.push_back({data.info.epoch, data.info.start_sample, data.info.sample_count, data.elements.size(),
                          std::move(planes)});
        if (data.info.start_sample < total) render.add(*scene);
        pcm_start += std::size_t{data.info.sample_count} * 2;
        chunk = chunk == 397 ? 1000 : 397;
    }
}

// A host replaying a capture: documents go to the reader, which then takes
// their PCM from the media recording at pcm_start.
struct Host {
    std::unique_ptr<AdmSerialReceiver> receiver;
    std::unique_ptr<AdmSerialReader> serial = reader();
    std::vector<float> media;
    Render render{7};
    std::uint64_t epoch = 7;
    std::vector<AdmSerialDelivery> events; // Documents without their text.
    std::vector<std::int64_t> at;          // The arrival time of each event's call.
    std::vector<AdmSerialFrame> headers;
    std::vector<Scene> scenes;
    std::vector<std::string> documents;
    std::int64_t now{};

    // Places frame k's PCM at media time origin + where(k).
    template <class Where>
    Host(AdmSerialReceiverOptions options, Where where, std::optional<AdmSerialMediaClock> clock = {}) {
        options.sample_rate = rate;
        receiver = clock ? AdmSerialReceiver::create_with_clock(options, *clock) : AdmSerialReceiver::create(options);
        media.assign(std::size_t{total + 4 * frame_samples} * 2, 0.0f);
        for (unsigned k = 0; k < frames; ++k)
            std::copy_n(pcm().begin() + std::size_t{k} * frame_samples * 2, frame_samples * 2,
                        media.begin() + static_cast<std::ptrdiff_t>(where(k)) * 2);
    }
    explicit Host(AdmSerialReceiverOptions options = {})
        : Host(std::move(options), [](unsigned k) { return std::int64_t{k} * frame_samples; }) {}

    void take(std::vector<AdmSerialDelivery> deliveries) {
        for (auto& d : deliveries) {
            if (d.kind == AdmSerialDeliveryKind::document) {
                const auto h = serial->push(d.document);
                documents.push_back(std::move(d.document));
                CHECK(h.header.counter == d.counter && h.header.sample_count == d.pcm_count);
                CHECK((h.status == AdmSerialStatus::partial) == (d.pcm_count == 0));
                if (h.epoch != epoch) render.reset(epoch = h.epoch);
                headers.push_back(h);
                CHECK(d.pcm_start >= static_cast<std::int64_t>(media_origin) &&
                      d.pcm_start + d.pcm_count <= static_cast<std::int64_t>(media_origin + media.size() / 2));
                read_pcm(*serial, media.data() + (d.pcm_start - static_cast<std::int64_t>(media_origin)) * 2,
                         render, scenes);
                CHECK(serial->remaining() == 0);
            }
            events.push_back(std::move(d));
            at.push_back(now);
        }
    }
    void send(const Piece& p, std::int64_t arrival) {
        now = arrival;
        take(receiver->receive({p.sequence, p.timestamp, arrival, p.first, p.last, p.payload}));
    }
    void play(const std::vector<Piece>& order, std::int64_t step = 10) {
        for (const auto& p : order) send(p, now + step);
    }
    void finish() { take(receiver->finish()); }

    std::vector<const AdmSerialDelivery*> of(AdmSerialDeliveryKind kind) const {
        std::vector<const AdmSerialDelivery*> out;
        for (const auto& e : events)
            if (e.kind == kind) out.push_back(&e);
        return out;
    }
};

// The same documents pushed straight into a reader, with PCM from pcm().
std::vector<Scene> direct(const std::vector<std::pair<std::string, unsigned>>& docs) {
    auto serial = reader();
    Render render(7);
    std::uint64_t epoch = 7;
    std::vector<Scene> scenes;
    for (const auto& [doc, k] : docs) {
        const auto h = serial->push(doc);
        if (h.status == AdmSerialStatus::partial) continue;
        if (h.epoch != epoch) render.reset(epoch = h.epoch);
        read_pcm(*serial, pcm().data() + std::size_t{k} * frame_samples * 2, render, scenes);
    }
    return scenes;
}

std::vector<std::string> mixed_documents() {
    std::vector<std::string> docs;
    for (unsigned k = 0; k < frames; ++k) docs.push_back(frame(k % 3 == 0 ? full(k) : intermediate(k)));
    return docs;
}

void receiver_reorders() {
    // An intermediate flow and a stale copy of frame 2 sent after frame 3,
    // in 211-byte fragments. Each run of six is reversed and every ninth
    // fragment is followed by a copy of the third before it.
    std::vector<Sent> docs{sent(frame(full(0)), 0)};
    for (unsigned k = 1; k < frames; ++k) docs.push_back(sent(frame(intermediate(k)), k));
    docs.insert(docs.begin() + 4, docs[2]);
    const auto wire = pieces(docs, 65530, 211);
    std::vector<Piece> order;
    for (std::size_t run = 0; run < wire.size(); run += 6)
        for (auto i = std::min(run + 6, wire.size()); i-- > run;) order.push_back(wire[i]);
    std::size_t copies = 0;
    for (std::size_t i = 9; i < order.size(); i += 10, ++copies) order.insert(order.begin() + i + 1, order[i - 3]);

    Host host;
    host.play(order);
    host.finish();
    CHECK(host.of(AdmSerialDeliveryKind::duplicate).size() == copies);
    CHECK(host.of(AdmSerialDeliveryKind::lost).empty() && host.of(AdmSerialDeliveryKind::late).empty());
    const auto stale = host.of(AdmSerialDeliveryKind::dropped);
    CHECK(stale.size() == 1 && stale[0]->drop == AdmSerialDropReason::repeated && stale[0]->counter == 3);
    const auto delivered = host.of(AdmSerialDeliveryKind::document);
    CHECK(delivered.size() == frames);
    for (unsigned k = 0; k < frames; ++k) {
        const auto& d = *delivered[k];
        CHECK(host.documents[k] == docs[k < 4 ? k : k + 1].document);
        CHECK(d.counter == k + 1 && d.pcm_count == frame_samples && !d.realigned);
        CHECK(d.timestamp == static_cast<std::int64_t>(media_origin) + k * frame_samples && d.pcm_start == d.timestamp);
        CHECK(d.frame_start == std::int64_t{36000} * rate + k * frame_samples);
        CHECK(k == 0 ? !d.pcm_skip : d.pcm_skip == 0);
        CHECK(host.headers[k].status == AdmSerialStatus::presented && host.headers[k].epoch == 7);
    }
    // Sequence numbers wrap at 16 bits.
    CHECK(((delivered.back()->sequence + delivered.back()->count) & 0xFFFF) == ((65530 + wire.size()) & 0xFFFF));
    CHECK(delivered.back()->sequence < 65530);
    same(reference(), host.render.out);
    std::vector<std::pair<std::string, unsigned>> straight;
    for (unsigned k = 0; k < frames; ++k) straight.emplace_back(host.documents[k], k);
    CHECK(host.scenes == direct(straight));
}

void receiver_losses() {
    // A mixed flow loses one fragment inside frame 1. The gap expires 200
    // samples after the fragment behind it arrived; frame 1 is dropped, frame
    // 2 waits and the full frame 3 resynchronises. Block 3 ramps from block
    // 2, which the reader never saw: frame 3 carries initialization blocks,
    // as a sender would for random access mid-ramp.
    auto docs = mixed_documents();
    auto restart = full(3);
    restart.afe = static_elements() + channel(1, {3}, initial_block(1, 2)) + channel(2, {3}, initial_block(2, 2));
    docs[3] = frame(restart);
    std::vector<Sent> wire_docs;
    for (unsigned k = 0; k < frames; ++k) wire_docs.push_back(sent(docs[k], k));
    auto wire = pieces(wire_docs, 100, 150);
    const auto first1 = static_cast<std::size_t>(std::ranges::find_if(wire, [](const Piece& p) {
                                                     return p.first && p.timestamp == media_origin + frame_samples;
                                                 }) - wire.begin());
    const auto missing = wire[first1 + 2];
    auto order = wire;
    order.erase(order.begin() + static_cast<std::ptrdiff_t>(first1) + 2);
    AdmSerialReceiverOptions options;
    options.timeout = 200;
    Host host(options);
    host.play(order);
    host.send(missing, host.now + 10);
    host.finish();

    const auto lost = host.of(AdmSerialDeliveryKind::lost);
    CHECK(lost.size() == 1 && lost[0]->sequence == missing.sequence && lost[0]->count == 1);
    CHECK(lost[0]->loss == AdmSerialLossReason::timeout);
    const auto behind = static_cast<std::int64_t>(first1 + 3) * 10; // The arrival of the fragment after the gap.
    const auto when = std::ranges::find_if(host.events, [](const auto& e) { return e.kind == AdmSerialDeliveryKind::lost; });
    CHECK(host.at[static_cast<std::size_t>(when - host.events.begin())] == behind + 200);
    const auto dropped = host.of(AdmSerialDeliveryKind::dropped);
    CHECK(dropped.size() == 1 && dropped[0]->drop == AdmSerialDropReason::incomplete);
    // The document holds the fragments around the gap.
    const auto parts = std::ranges::count_if(wire, [&](const Piece& p) { return p.timestamp == missing.timestamp; });
    CHECK(dropped[0]->sequence == wire[first1].sequence && dropped[0]->count == static_cast<std::uint64_t>(parts) - 1);
    CHECK(dropped[0]->timestamp == static_cast<std::int64_t>(missing.timestamp));
    const auto late = host.of(AdmSerialDeliveryKind::late);
    CHECK(late.size() == 1 && late[0]->sequence == missing.sequence);

    const auto delivered = host.of(AdmSerialDeliveryKind::document);
    CHECK(delivered.size() == 5 && delivered[1]->counter == 3 && delivered[1]->pcm_skip == frame_samples);
    CHECK(host.headers[1].status == AdmSerialStatus::waiting && host.headers[1].epoch == 8);
    CHECK(host.headers[2].status == AdmSerialStatus::resynchronised && host.headers[2].epoch == 8);
    CHECK(host.headers[3].status == AdmSerialStatus::presented && host.headers[4].status == AdmSerialStatus::presented);
    same(reference(3 * frame_samples), host.render.out, 3 * frame_samples);
    CHECK(host.scenes == direct({{docs[0], 0}, {docs[2], 2}, {docs[3], 3}, {docs[4], 4}, {docs[5], 5}}));

    // A whole lost frame leaves the next complete document whole.
    order = wire;
    order.erase(std::ranges::remove_if(order, [](const Piece& p) {
                    return p.timestamp == media_origin + 2 * frame_samples;
                }).begin(), order.end());
    Host whole(options);
    whole.play(order);
    whole.finish();
    CHECK(whole.of(AdmSerialDeliveryKind::document).size() == 5 && whole.of(AdmSerialDeliveryKind::dropped).empty());
    CHECK(whole.headers[2].status == AdmSerialStatus::resynchronised);
}

void receiver_bounds() {
    std::vector<Sent> docs;
    for (unsigned k = 0; k < frames; ++k) docs.push_back(sent(frame(full(k)), k));
    const auto wire = pieces(docs, 0, 150);
    auto order = wire;
    order.erase(order.begin() + 3);
    const auto reason = [](const Host& host) {
        const auto lost = host.of(AdmSerialDeliveryKind::lost);
        CHECK(lost.size() == 1 && lost[0]->sequence == 3 && lost[0]->count == 1);
        return *lost[0]->loss;
    };

    // Three fragments may wait behind the gap; the fourth gives it up at once.
    AdmSerialReceiverOptions options;
    options.max_reorder = 3;
    options.timeout = 1'000'000;
    Host bounded(options);
    for (std::size_t i = 0; i < 6; ++i) bounded.send(order[i], 0);
    CHECK(bounded.of(AdmSerialDeliveryKind::lost).empty());
    bounded.send(order[6], 0);
    CHECK(reason(bounded) == AdmSerialLossReason::reorder_limit);

    // So does a byte budget, here the three assembled and three held fragments.
    options.max_reorder = 64;
    options.max_pending_bytes = 6 * 150 - 1;
    Host budget(options);
    for (std::size_t i = 0; i < 5; ++i) budget.send(order[i], 0);
    CHECK(budget.of(AdmSerialDeliveryKind::lost).empty());
    budget.send(order[5], 0);
    CHECK(reason(budget) == AdmSerialLossReason::byte_limit);

    // Time passes without a fragment, or the capture ends.
    options.max_pending_bytes = 0;
    options.timeout = 500;
    Host idle(options);
    for (std::size_t i = 0; i < 5; ++i) idle.send(order[i], 100);
    idle.take(idle.receiver->advance(599));
    CHECK(idle.of(AdmSerialDeliveryKind::lost).empty());
    idle.take(idle.receiver->advance(600));
    CHECK(reason(idle) == AdmSerialLossReason::timeout);
    options.timeout = 1'000'000;
    options.max_reorder = 1000;
    Host ended(options);
    for (std::size_t i = 0; i < order.size() - 1; ++i) ended.send(order[i], 0);
    ended.finish();
    CHECK(reason(ended) == AdmSerialLossReason::finish);
    // The last document has no last fragment.
    const auto dropped = ended.of(AdmSerialDeliveryKind::dropped);
    CHECK(dropped.size() == 2 && dropped[1]->drop == AdmSerialDropReason::incomplete && dropped[1]->counter == 0);
    CHECK(dropped[1]->timestamp == static_cast<std::int64_t>(media_origin) + 5 * frame_samples);
    CHECK(ended.of(AdmSerialDeliveryKind::document).size() == 4);

    // 64-bit counters, and a document whose first fragment lost its flag:
    // the run up to its last fragment is dropped.
    options.sequence_bits = options.timestamp_bits = 64;
    Host wide(options);
    auto orphan = wire;
    const auto head = std::ranges::find_if(orphan, [](const Piece& p) { return p.first && p.sequence > 0; });
    head->first = false;
    wide.play(orphan);
    wide.finish();
    const auto merged = wide.of(AdmSerialDeliveryKind::dropped);
    CHECK(merged.size() == 1 && merged[0]->drop == AdmSerialDropReason::incomplete);
    CHECK(merged[0]->sequence == head->sequence && merged[0]->timestamp == static_cast<std::int64_t>(head->timestamp));
    CHECK(wide.of(AdmSerialDeliveryKind::document).size() == 5);
    CHECK(wide.headers[0].status == AdmSerialStatus::presented && wide.headers[1].status == AdmSerialStatus::resynchronised);

    // A fragment exceeding the document budget still expires a gap and
    // reports its own drop, then the next in-budget document is usable.
    options.limits.max_axml_bytes = docs[0].document.size();
    Host limited(options);
    limited.send({1, media_origin, true, true, docs[0].document}, 0);
    limited.finish();
    limited.send({3, media_origin + frame_samples, true, true, docs[0].document + " "}, 1);
    CHECK(limited.events.size() == 3 && limited.events[1].loss == AdmSerialLossReason::byte_limit &&
          limited.events[2].drop == AdmSerialDropReason::oversized);
    limited.send({4, docs[2].timestamp, true, true, docs[2].document}, 2);
    CHECK(limited.headers.size() == 2 && limited.headers.back().status == AdmSerialStatus::resynchronised);

    REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { wide.send(wire[0], wide.now - 1); });
    const auto edited = [](auto edit) {
        AdmSerialReceiverOptions o;
        o.sample_rate = rate;
        edit(o);
        return o;
    };
    for (const auto& bad : {AdmSerialReceiverOptions{}, edited([](auto& o) { o.sequence_bits = 7; }),
                            edited([](auto& o) { o.timestamp_bits = 8; }), edited([](auto& o) { o.max_reorder = 0; }),
                            edited([](auto& o) { o.max_reorder = 32768; }),
                            edited([](auto& o) { o.limits.max_xml_expanded_name_bytes = 0; })})
        REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { (void)AdmSerialReceiver::create(bad); });
}

void receiver_deadlines() {
    // Delivering a fragment advances the same clock as advance(). At the
    // deadline it can no longer repair the gap, even without an idle tick.
    for (int elapsed : {19, 20, 21}) {
        AdmSerialReceiverOptions options;
        options.timeout = 20;
        Host host(options);
        const auto wire = pieces({sent(frame(full(0)), 0), sent(frame(full(1)), 1), sent(frame(full(2)), 2)}, 10, 8192);
        host.send(wire[0], 0);
        host.send(wire[2], 30);
        host.send(wire[1], 30 + elapsed);
        host.finish();
        const auto docs = host.of(AdmSerialDeliveryKind::document);
        if (elapsed < 20) {
            CHECK(host.events.size() == 3 && docs.size() == 3 && docs.back()->pcm_skip == 0);
        } else {
            CHECK(host.events.size() == 4 && docs.size() == 2 && docs.back()->pcm_skip == frame_samples);
            CHECK(host.events[1].loss == AdmSerialLossReason::timeout && host.events[1].sequence == 11);
            CHECK(host.events.back().kind == AdmSerialDeliveryKind::late);
            CHECK(host.headers.back().status == AdmSerialStatus::resynchronised);
        }
    }
}

void receiver_counter_edges() {
    AdmSerialReceiverOptions options;
    options.sample_rate = rate;
    options.timestamp_bits = 64;
    const auto first = frame(full(0)), second = frame(full(1));
    constexpr auto low = std::numeric_limits<std::int64_t>::min();
    constexpr auto high = std::numeric_limits<std::int64_t>::max();
    for (const unsigned bits : {63u, 64u}) {
        options.sequence_bits = bits;
        const auto end = std::numeric_limits<std::uint64_t>::max() >> (64 - bits);
        const AdmSerialFragment a{end, std::uint64_t{0} - frame_samples, low, true, true, first};
        const AdmSerialFragment b{0, 0, low, true, true, second};
        for (bool reverse : {false, true}) {
            auto receiver = AdmSerialReceiver::create(options);
            CHECK(receiver->receive(reverse ? b : a).empty());
            CHECK(receiver->receive(reverse ? a : b).empty());
            const auto docs = receiver->advance(high);
            CHECK(docs.size() == 2 && docs[0].document == first && docs[1].document == second);
            CHECK(docs[0].sequence == end && docs[1].sequence == 0);
            CHECK(docs[0].pcm_start == -std::int64_t{frame_samples} && docs[1].pcm_start == 0);
            CHECK(docs[1].pcm_skip == 0 && !docs[1].realigned);
        }
    }

    // At a wrapped gap the nearest held fragment comes before the
    // numerically lowest one. Count only the missing wire numbers.
    options.sequence_bits = 16;
    auto gap = AdmSerialReceiver::create(options);
    CHECK(gap->receive({65532, 0, 0, true, true, first}).empty());
    CHECK(gap->receive({1, 2 * frame_samples, 0, true, true, frame(full(2))}).empty());
    CHECK(gap->receive({65534, frame_samples, 0, true, true, second}).empty());
    const auto split = gap->finish();
    CHECK(split.size() == 5 && split[0].document == first && split[2].document == second && split[4].counter == 3);
    CHECK(split[1].loss == AdmSerialLossReason::finish && split[1].sequence == 65533 && split[1].count == 1);
    CHECK(split[3].loss == AdmSerialLossReason::finish && split[3].sequence == 65535 && split[3].count == 2);

    // The end of the interval must fit too. Dropping a frame must leave the
    // last usable anchor in place for a replacement.
    auto receiver = AdmSerialReceiver::create(options);
    CHECK(receiver->receive({1, high - frame_samples + 1, 0, true, true, first}).empty());
    CHECK(receiver->receive({2, high - frame_samples, 0, true, true, first}).empty());
    const auto boundary = receiver->finish();
    CHECK(boundary.size() == 2 && boundary[0].drop == AdmSerialDropReason::invalid);
    CHECK(boundary[1].document == first && boundary[1].pcm_start == high - frame_samples);
    const auto beyond = receiver->receive({3, std::uint64_t{1} << 63, 0, true, true, second});
    CHECK(beyond.size() == 1 && beyond[0].drop == AdmSerialDropReason::invalid);

    // A one-second frame exceeds half a cycle of this media clock. Its
    // successor starts exactly at the end of the previous PCM.
    options.timestamp_bits = 16;
    auto long_frame = first;
    constexpr auto duration = "duration=\"00:00:00.02000\""sv;
    long_frame.replace(long_frame.find(duration), duration.size(), "duration=\"00:00:01.00000\"");
    auto following = second;
    const auto start = time(10, 1);
    following.replace(following.find(start), start.size(), "10:00:01.00000");
    for (const auto ticks : {0u, rate, 90'000u}) {
        receiver = ticks ? AdmSerialReceiver::create_with_clock(options, {ticks, 32000, 32000})
                         : AdmSerialReceiver::create(options);
        const auto next = 32000 + (ticks ? ticks : rate);
        CHECK(receiver->receive({1, 32000, 0, true, true, long_frame}).empty());
        CHECK(receiver->receive({2, next, 0, true, true, following}).empty());
        const auto docs = receiver->finish();
        CHECK(docs.size() == 2 && docs[0].pcm_count == rate && docs[1].document == following);
        CHECK(docs[1].timestamp == next && docs[1].pcm_start == 32000 + rate);
        CHECK(docs[1].pcm_skip == 0 && !docs[1].realigned);
    }
}

void receiver_media_clock() {
    // The 90 kHz anchor falls one PCM sample after the first timestamp,
    // across a wire wrap. From frame 3 on, skip 481 actual recording samples.
    constexpr std::int64_t anchor = (std::int64_t{1} << 34) + 1;
    const auto position = [](unsigned k) { return k * frame_samples + (k >= 3 ? 481u : 0u); };
    const AdmSerialMediaClock clock{90'000, anchor, media_origin + 1};
    std::vector<Sent> docs;
    std::vector<std::pair<std::string, unsigned>> straight;
    for (unsigned k = 0; k < frames; ++k) {
        for (const auto& doc : divided(full(k), rotation(k))) {
            docs.push_back({doc, static_cast<std::uint64_t>(anchor - 2 + k * 1800 + (k >= 3 ? 902 : 0))});
            straight.emplace_back(doc, k);
        }
    }
    auto wire = pieces(docs, 65530, 193);
    for (std::size_t i = 1; i < wire.size(); i += 2) std::swap(wire[i - 1], wire[i]);
    Host host({.timestamp_bits = 16}, position, clock);
    host.play(wire);
    host.finish();
    CHECK(host.events.size() == docs.size());
    for (std::size_t i = 0; i < docs.size(); ++i) {
        const auto& d = host.events[i];
        const auto k = straight[i].second;
        CHECK(d.kind == AdmSerialDeliveryKind::document && d.timestamp == static_cast<std::int64_t>(docs[i].timestamp));
        CHECK(d.pcm_start == static_cast<std::int64_t>(media_origin + position(k)));
        CHECK(d.realigned == (k == 3 && straight[i - 1].second == 2));
        if (k && d.pcm_count) CHECK(d.pcm_skip == (k == 3 ? 481 : 0));
        else CHECK(!d.pcm_skip);
    }
    CHECK(host.scenes == direct(straight));
    same(reference(), host.render.out);

    // 1024 samples at 44.1 kHz occupy 102400/49 ticks at 90 kHz. Summing
    // rounded durations would drift across this sequence of 16-bit wraps.
    AdmSerialReceiverOptions options{.sample_rate = 44'100, .timestamp_bits = 16, .max_reorder = 100};
    auto receiver = AdmSerialReceiver::create_with_clock(options, {90'000, 0, 0});
    for (unsigned k = 0; k < 100; ++k) {
        auto f = intermediate(0);
        f.counter = k + 1;
        auto text = frame(f);
        text.replace(text.find(time(10, 0)), time(10, 0).size(), std::to_string(k * 1024) + "S44100");
        text.replace(text.find(time(0, 1)), time(0, 1).size(), "1024S44100");
        const auto ticks = (k * 102400 + 24) / 49;
        CHECK(receiver->receive({k, ticks, 0, true, true, text}).empty());
    }
    const auto events = receiver->finish();
    CHECK(events.size() == 100);
    for (unsigned k = 0; k < events.size(); ++k) {
        const auto& d = events[k];
        CHECK(d.kind == AdmSerialDeliveryKind::document && d.timestamp == (k * 102400 + 24) / 49);
        CHECK(d.pcm_start == k * 1024 && d.frame_start == d.pcm_start);
        CHECK(d.pcm_count == 1024 && !d.realigned && (!k || d.pcm_skip == 0));
    }
}

void receiver_coarse_media_clock() {
    // 24000/1001 fps: each frame spans 3753.75 ticks at 90 kHz. At
    // 192 kHz, converting the rounded starts back in isolation yields
    // 8009, 16017 and 24023 samples instead of 8008, 16016 and 24024.
    const auto video = [](std::string text, unsigned k) {
        const auto stamp = time(10, k);
        text.replace(text.find(stamp), stamp.size(), std::to_string(36'000 * 24'000 + k * 1001) + "S24000");
        static const std::regex start(R"re( rtime="[^"]+")re"), duration(R"re( duration="[^"]+")re");
        char rtime[48];
        std::snprintf(rtime, sizeof rtime, " rtime=\"00:00:00.%05uS24000\"", k * 1001);
        text = std::regex_replace(text, start, rtime);
        return std::regex_replace(text, duration, " duration=\"00:00:00.01001S24000\"");
    };

    const auto capture = [&](unsigned hz, bool changing) {
        const auto count = hz / 24'000 * 1001;
        constexpr std::int64_t anchor = (std::int64_t{1} << 33) - 5000;
        // Measurements at frame boundaries 1, 2, 4 and 6. Frame 3 begins
        // half a tick before its wire timestamp, even after the missed frame.
        static constexpr std::int64_t observed[]{0, 3754, 7508, 11264, 15019, 18771, 22523};
        const auto tick = [&](unsigned k) { return anchor + (changing ? observed[k] : (k * 15015 + 2) / 4); };
        const AdmSerialClockPoint points[]{{tick(1), count}, {tick(2), 2 * count},
                                           {tick(4), 4 * count}, {tick(6), 6 * count}};
        const AdmSerialReceiverOptions options{.sample_rate = hz, .sequence_bits = 8, .timestamp_bits = 16};
        auto receiver = changing ? AdmSerialReceiver::create_with_clock_points(options, points)
                                 : AdmSerialReceiver::create_with_clock(options, {90'000, anchor, 0});
        auto serial = AdmSerialReader::create({.sample_rate = hz, .channels = 2});
        std::vector<float> audio(2 * frames * count);
        for (unsigned i = 0; i < frames * count; ++i) audio[2 * i] = -(i + 1.f) / 65536;
        unsigned seq = 252;
        for (unsigned k = 0; k < frames; ++k) {
            audio[2 * k * count + 1] = 0.5f;
            const auto stamp = static_cast<std::uint64_t>(tick(k));
            // Lose wire number 255, then recover with all four chunks of
            // frame 3 after both sequence and timestamp have wrapped.
            const auto docs = k == 2 ? divided(full(k), rotation(0)) : std::vector{frame(full(k))};
            for (const auto& doc : docs) {
                const auto text = video(doc, k);
                const std::string_view bytes(text);
                CHECK(receiver->receive({seq++, stamp, 0, true, false, bytes.substr(0, 100)}).empty());
                if (k == 1) ++seq;
                else CHECK(receiver->receive({seq++, stamp, 0, false, true, bytes.substr(100)}).empty());
            }
        }
        unsigned delivered = 0;
        for (const auto& d : receiver->finish()) {
            if (d.kind != AdmSerialDeliveryKind::document) continue;
            const auto k = d.counter - 1;
            CHECK(k < frames && k != 1 && d.pcm_start == static_cast<std::int64_t>(k * count));
            CHECK(!d.realigned && d.timestamp == tick(k));
            const auto header = serial->push(d.document);
            if (!d.pcm_count) continue;
            CHECK(d.pcm_count == count && (!k || d.pcm_skip == (k == 2 ? count : 0)));
            CHECK(header.status == (k == 2 ? AdmSerialStatus::resynchronised : AdmSerialStatus::presented));
            const auto scene = serial->read(audio.data() + 2 * d.pcm_start, count);
            CHECK(scene && scene->data().info.start_sample == d.pcm_start && scene->data().info.sample_count == count);
            const auto* one = scene->plane(serial->metadata()->elements.at(0).signal);
            const auto* two = scene->plane(serial->metadata()->elements.at(1).signal);
            CHECK(one && two);
            for (unsigned i = 0; i < count; ++i) {
                CHECK(one->samples[i] == (i ? 0.f : 0.5f));
                CHECK(two->samples[i] == audio[2 * (k * count + i)]);
            }
            if (k == 3) {
                const auto& object = std::get<MonoObject>(scene->data().elements.front().content);
                const auto& motion = std::get<AdmRamp<AdmPolarState>>(object.initial);
                CHECK(motion.first.azimuth == -6 && motion.last.azimuth == 6);
            }
            ++delivered;
        }
        CHECK(delivered == frames - 1);
    };
    for (unsigned hz : {48'000u, 96'000u, 192'000u}) {
        capture(hz, false);
        capture(hz, true);
    }

    // A different flow cannot inherit the offset. A real tick change
    // also overrides the predicted start, including a backwards jump.
    const auto pair = [&](unsigned tick, bool new_flow, unsigned first_count = 8008) {
        auto receiver = AdmSerialReceiver::create_with_clock({.sample_rate = 192'000}, {90'000, 0, 0});
        const auto first = edit(full(0), time(0, 1), std::to_string(first_count) + "S192000");
        auto second = video(frame(full(1)), 1);
        if (new_flow) second.replace(second.find("0f3c2a7e"), 8, "1f3c2a7e");
        CHECK(receiver->receive({0, 0, 0, true, true, first}).empty());
        CHECK(receiver->receive({1, tick, 0, true, true, second}).empty());
        return receiver->finish().at(1);
    };
    const auto changed = pair(3754, true), later = pair(3755, false);
    CHECK(changed.pcm_start == 8009 && changed.realigned && changed.pcm_skip == 1);
    CHECK(later.pcm_start == 8011 && later.realigned && later.pcm_skip == 3);
    CHECK(pair(3753, false).drop == AdmSerialDropReason::overlap);
    // Tick 3754 names both 8008 and 8009. If the previous frame used
    // 8008 already, switch to 8009 instead of creating an overlap.
    const auto used = pair(3754, false, 8009);
    CHECK(used.pcm_start == 8009 && used.realigned && used.pcm_skip == 0);
}

constexpr auto split_transport =
    R"(<transportTrackFormat transportID="TP_0001"><audioTrack trackID="1">)"
    R"(<audioTrackUIDRef>ATU_00000002</audioTrackUIDRef></audioTrack></transportTrackFormat>)"
    R"(<transportTrackFormat transportID="TP_0002"><audioTrack trackID="1">)"
    R"(<audioTrackUIDRef>ATU_00000001</audioTrackUIDRef></audioTrack></transportTrackFormat>)";

void receiver_clock_span() {
    // Two recordings of the same programme carry its metadata on separate
    // 90 kHz clocks at -50 and +50 ppm. Calibrate for two seconds, then join
    // six hours after the first reading, just before a 32-bit wire wrap.
    constexpr unsigned n = 10;
    for (const auto hz : {44'100u, 192'000u}) {
        const auto count = hz / 50;
        const auto capture = [&](std::int64_t ticks, std::int64_t origin, std::int64_t offset, unsigned gap) {
            constexpr auto elapsed = 6 * 3600LL;
            const AdmSerialClockPoint first{origin - elapsed * ticks / 2, offset - elapsed * hz};
            auto receiver = AdmSerialReceiver::create_with_clock_span(
                {.sample_rate = hz, .sequence_bits = 8}, first, {first.timestamp + ticks, first.pcm_sample + 2 * hz});
            const auto position = [gap](unsigned k) { return k + (k >= 8 ? gap : 0); };
            const auto timestamp = [&](unsigned k) { return origin + (position(k) * ticks + 50) / 100; };
            for (unsigned k = 0; k < n; ++k) {
                if (k == 1) continue; // Wire sequence 255 is missing.
                const auto stamp = static_cast<std::uint32_t>(timestamp(k));
                const auto text = edit(full(k), transport, split_transport);
                CHECK(receiver->receive({254 + k, stamp, k, true, true, text}).empty());
            }
            const auto events = receiver->finish();
            CHECK(events.size() == n && events[1].kind == AdmSerialDeliveryKind::lost && events[1].count == 1);
            for (unsigned k = 0; k < n; ++k) {
                if (k == 1) continue;
                const auto& d = events[k];
                CHECK(d.kind == AdmSerialDeliveryKind::document && d.counter == k + 1);
                CHECK(d.timestamp == timestamp(k) && d.realigned == (k == 8 && gap));
                CHECK(d.pcm_start == offset + position(k) * count && d.pcm_count == count);
                if (k) CHECK(d.pcm_skip == (k == 2 ? count : k == 8 ? gap * count : 0));
            }
            return events;
        };
        // Only the second recording contains an extra 40 ms before frame 9.
        const auto a = capture(179'991, (std::int64_t{1} << 54) - 1201, -117, 0);
        const auto b = capture(180'009, -3051, 207, 2);

        auto serial = AdmSerialReader::create({.sample_rate = hz, .transports = {{"TP_0001", 1}, {"TP_0002", 1}}});
        std::vector<float> left(n * count), right(n * count);
        for (unsigned i = 0; i < n * count; ++i) {
            left[i] = static_cast<float>(i + 1) / 65536;
            right[i] = -left[i];
        }
        auto delayed = right;
        delayed.insert(delayed.begin() + 8 * count, 2 * count, 0.0f);
        for (unsigned k = 0; k < n; ++k) {
            if (k == 1) continue;
            const auto h = serial->push(a[k].document);
            CHECK(h.status == (k == 2 ? AdmSerialStatus::resynchronised : AdmSerialStatus::presented));
            CHECK(h.header.start_sample == k * count);
            const AdmTransportPcm inputs[]{
                {"TP_0002", delayed.data() + (b[k].pcm_start - 207), h.header.start_sample, h.epoch, hz, 1, count},
                {"TP_0001", left.data() + (a[k].pcm_start + 117), h.header.start_sample, h.epoch, hz, 1, count}};
            const auto scene = serial->read_multi(inputs, count);
            CHECK(scene && scene->data().info.sample_count == count && scene->data().info.start_sample == k * count);
            const auto* one = scene->plane(serial->metadata()->elements.at(0).signal);
            const auto* two = scene->plane(serial->metadata()->elements.at(1).signal);
            const auto start = k * count;
            CHECK(one && std::equal(one->samples.begin(), one->samples.end(),
                                    right.begin() + start, right.begin() + start + count));
            CHECK(two && std::equal(two->samples.begin(), two->samples.end(),
                                    left.begin() + start, left.begin() + start + count));
        }
    }
}

void receiver_clock_points() {
    // Three six-hour intervals at -50, +50 and -50 ppm relative to 90 kHz.
    // Four-hour frames cross calibration points and many 16-bit wraps.
    constexpr std::int64_t base = (std::int64_t{1} << 54) - 17;
    constexpr std::int64_t ticks[]{0, 1'295'935'200, 2'591'935'200, 3'888'000'000, 5'183'935'200, 6'479'870'400};
    for (const auto hz : {44'100u, 192'000u}) {
        const auto hour = std::int64_t{3600} * hz;
        AdmSerialClockPoint points[]{{base, -117}, {base + 1'943'902'800, 6 * hour - 117},
                                     {base + 3'888'000'000, 12 * hour - 117},
                                     {base + 5'831'902'800, 18 * hour - 117}};
        auto receiver = AdmSerialReceiver::create_with_clock_points({.sample_rate = hz, .timestamp_bits = 16}, points);
        std::ranges::fill(points, AdmSerialClockPoint{});
        for (unsigned k = 0; k < std::size(ticks); ++k) {
            auto text = edit(intermediate(k), time(10, k), time(10 + 4 * k, 0));
            text.replace(text.find(time(0, 1)), time(0, 1).size(), time(4, 0));
            const auto wire = static_cast<std::uint16_t>(base + ticks[k]);
            CHECK(receiver->receive({k, wire, 0, true, true, text}).empty());
        }
        const auto docs = receiver->finish();
        CHECK(docs.size() == std::size(ticks));
        for (unsigned k = 0; k < docs.size(); ++k) {
            const auto& d = docs[k];
            CHECK(d.kind == AdmSerialDeliveryKind::document && d.timestamp == base + ticks[k]);
            CHECK(d.pcm_start == k * 4 * hour - 117 && d.pcm_count == 4 * hour);
            CHECK(!d.realigned && (!k || d.pcm_skip == 0));
        }
    }

    // At tick 320 the preceding coarse interval still names sample 960,
    // even though the next interval has two ticks per sample.
    const AdmSerialClockPoint points[]{{0, 0}, {320, 961}, {2240, 1921}};
    auto receiver = AdmSerialReceiver::create_with_clock_points({.sample_rate = rate}, points);
    CHECK(receiver->receive({0, 0, 0, true, true, frame(full(0))}).empty());
    CHECK(receiver->receive({1, 320, 0, true, true, frame(full(1))}).empty());
    // In the finer interval a three-sample jump changes the offset once.
    CHECK(receiver->receive({2, 2244, 0, true, true, frame(full(2))}).empty());
    CHECK(receiver->receive({3, 4164, 0, true, true, frame(full(3))}).empty());
    const auto docs = receiver->finish();
    CHECK(docs.size() == 4 && docs[1].pcm_start == 960 && docs[1].pcm_skip == 0 && !docs[1].realigned);
    CHECK(docs[2].pcm_start == 1923 && docs[2].pcm_skip == 3 && docs[2].realigned);
    CHECK(docs[3].pcm_start == 2883 && docs[3].pcm_skip == 0 && !docs[3].realigned);
}

void receiver_clock_traces() {
    // Capture time in ms. The media counter changes from 90 to 91 ticks/ms
    // at 45 ms. The recorder changes from 48 to 49 samples/ms at 57 ms.
    // The first document is at 1/3 ms, 16 samples after the clock origin.
    constexpr auto start = INT64_MAX - 200;
    constexpr auto base = static_cast<std::int64_t>(media_origin);
    AdmSerialClockObservation media[]{{start, 65'000}, {start + 45, 69'050}, {start + 105, 74'510}};
    AdmSerialClockObservation samples[]{{start - 7, base - 352}, {start + 57, base + 2720},
                                        {start + 117, base + 5660}};
    constexpr std::uint64_t ticks[]{65'030, 66'830, 68'630, 70'445, 72'228, 74'010};
    const auto position = [](unsigned k) { return k * frame_samples + (k >= 3 ? 3 : 0); };
    Host host({}, position);
    host.receiver = AdmSerialReceiver::create_with_clock_traces(
        {.sample_rate = rate, .sequence_bits = 8, .timestamp_bits = 16}, media, samples);
    std::ranges::fill(media, AdmSerialClockObservation{});
    std::ranges::fill(samples, AdmSerialClockObservation{});
    host.receiver->set_frame_clock_tolerance(6); // The three-sample gap advances the wire clock by six ticks.
    std::vector<std::pair<std::string, unsigned>> straight;
    std::uint64_t sequence = 254;
    for (unsigned k = 0; k < frames; ++k) {
        if (k == 1) {
            ++sequence;
            continue;
        }
        const auto docs = k == 2 ? divided(full(k), {1}, 2) : std::vector{frame(full(k))};
        for (const auto& doc : docs) {
            host.send({sequence++, ticks[k], true, true, doc}, host.now + 1);
            straight.emplace_back(doc, k);
        }
    }
    host.finish();
    const auto delivered = host.of(AdmSerialDeliveryKind::document);
    CHECK(delivered.size() == straight.size() && host.of(AdmSerialDeliveryKind::lost).size() == 1);
    for (std::size_t i = 0; i < delivered.size(); ++i) {
        const auto k = straight[i].second;
        const auto& d = *delivered[i];
        CHECK(d.timestamp == static_cast<std::int64_t>(ticks[k]) && d.pcm_start == base + position(k));
        CHECK(d.realigned == (k == 3));
        if (k && d.pcm_count) CHECK(d.pcm_skip == (k == 2 ? frame_samples : k == 3 ? 3 : 0));
    }
    CHECK(host.headers[2].status == AdmSerialStatus::resynchronised && host.headers[2].epoch == 8);
    CHECK(host.scenes == direct(straight));
    same(reference(2 * frame_samples), host.render.out, 2 * frame_samples);
}

void receiver_frame_clock_tolerance() {
    const auto opening = frame(full(0));
    const auto resumed = edit(full(2), time(10, 2), "10:00:01.00000");
    // Exactly half a cycle from the calibration point, samples on
    // opposite sides of it are equally plausible. Retry with a cue.
    auto joining = AdmSerialReceiver::create_with_clock(
        {.sample_rate = rate, .timestamp_bits = 16}, {rate, 0, 0});
    const std::string_view bytes_of_first(opening);
    CHECK(joining->receive({0, 32768, 0, false, true, bytes_of_first.substr(80)}).empty());
    CHECK(joining->receive({65535, 32768, 1, true, false, bytes_of_first.substr(0, 80)}).empty());
    const auto ambiguous = joining->finish();
    CHECK(ambiguous.size() == 1 && ambiguous[0].drop == AdmSerialDropReason::timestamp);
    joining->set_frame_clock_anchor(36'000LL * rate, 32768, 0);
    const auto retry = joining->receive({1, 32768, 2, true, true, opening}).at(0);
    CHECK(retry.document == opening && retry.pcm_start == 32768 && !retry.pcm_skip);
    const auto start = [&] {
        auto r = AdmSerialReceiver::create_with_clock({.sample_rate = rate, .timestamp_bits = 16}, {90'000, 0, 0});
        CHECK(r->receive({1, 0, 0, true, true, opening}).empty());
        CHECK(r->finish().at(0).pcm_start == 0);
        return r;
    };
    // These wire ticks also describe a different recording with a much
    // shorter gap. The original contract still picks that recording.
    const auto legacy = start()->receive({2, 90'000, 1, true, true, resumed}).at(0);
    CHECK(legacy.timestamp == 24'464 && legacy.pcm_start == 13'047);

    auto r = start();
    const std::string_view bytes(resumed);
    CHECK(r->receive({2, 90'003, 1, true, false, bytes.substr(0, 80)}).empty());
    r->set_frame_clock_tolerance(2);
    REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { r->set_frame_clock_tolerance(32'768); });
    const auto rejected = r->receive({3, 90'003, 2, false, true, bytes.substr(80)}).at(0);
    CHECK(rejected.drop == AdmSerialDropReason::timestamp && !rejected.message.empty());
    CHECK(rejected.timestamp == 90'003 && rejected.frame_start == 36'001LL * rate &&
          rejected.frame_samples == frame_samples && !rejected.pcm_count);
    CHECK(r->receive({4, 89'997, 3, true, true, resumed}).at(0).drop == AdmSerialDropReason::timestamp);
    // An exact half cycle is ambiguous. No rejected observation moves the anchor.
    CHECK(r->receive({5, 90'000 + 32'768, 4, true, true, resumed}).at(0).drop == AdmSerialDropReason::timestamp);
    const auto accepted = r->receive({6, 90'002, 5, true, true, resumed}).at(0);
    CHECK(accepted.timestamp == 90'002 && accepted.pcm_start == 48'001 && accepted.pcm_skip == 47'041);
    CHECK(accepted.realigned && accepted.document == resumed);
    // A different flow has a new frame origin. It must keep the recording
    // clock and establish its own offset, even under a zero-tick limit.
    r->set_frame_clock_tolerance(0);
    const auto other = edit(full(0), "0f3c2a7e", "1f3c2a7e");
    const auto switched = r->receive({7, 91'802, 6, true, true, other}).at(0);
    CHECK(switched.document == other && switched.pcm_skip == 0 && switched.realigned);
    r->set_frame_clock_tolerance(std::nullopt);
    const auto jump = edit(full(3), "0f3c2a7e", "1f3c2a7e");
    CHECK(r->receive({8, 93'602, 7, true, true, jump}).at(0).pcm_skip == 0);

    // With a sample-based clock the first chunk selects the cycle. Turning
    // prediction off before the final chunk preserves that decision.
    auto raw = AdmSerialReceiver::create({.sample_rate = rate, .timestamp_bits = 16});
    raw->set_frame_clock_tolerance(1);
    CHECK(raw->receive({1, 0, 0, true, true, opening}).empty());
    CHECK(raw->finish().at(0).pcm_count == frame_samples);
    auto parts = divided(full(2), {1}, 2);
    for (auto& doc : parts) doc.replace(doc.find(time(10, 2)), time(10, 2).size(), "10:00:03.00000");
    CHECK(raw->receive({2, 143'999, 1, true, true, parts[0]}).at(0).timestamp == 143'999);
    raw->set_frame_clock_tolerance(std::nullopt);
    const auto final = raw->receive({3, 143'999, 2, true, true, parts[1]}).at(0);
    CHECK(final.document == parts[1] && final.pcm_start == 143'999 && final.pcm_skip == 143'039);
}

void receiver_frame_clock_anchor() {
    // A slate at S-ADM 10:00:00 marks recording sample 8. The 90 kHz
    // clock was measured one sample earlier and changes from -50 ppm
    // to +50 ppm at hour six. The first metadata arrives at hour nine.
    constexpr unsigned hz = 192'000, count = hz / 50;
    constexpr auto hour = 3600LL * hz;
    constexpr auto begin = 9 * hour + 8;
    const AdmSerialClockPoint points[]{{0, 7}, {1'943'902'800, 6 * hour + 7}, {3'888'000'000, 12 * hour + 7}};
    // 2,915,951,400 + 0.469 ticks for the first frame, then 1,800.09
    // per 20 ms. Converting the first rounded tick back loses one sample.
    constexpr std::uint64_t first = 2'915'951'400;
    const auto doc = [](unsigned k) { return edit(local(full(k)), time(10, k), time(19, k)); };
    auto r = AdmSerialReceiver::create_with_clock_points({.sample_rate = hz, .timestamp_bits = 16}, points);
    r->set_frame_clock_anchor(10 * hour, 8, 0);
    REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader,
            [&] { r->set_frame_clock_anchor(0, 0, 32'768); });
    CHECK(r->receive({65534, first + 1, 0, true, true, doc(0)}).empty());
    const auto opening = doc(0);
    const std::string_view bytes(opening);
    CHECK(r->receive({0, first, 1, false, true, bytes.substr(80)}).empty());
    CHECK(r->receive({65535, first, 1, true, false, bytes.substr(0, 80)}).empty());
    CHECK(r->receive({1, first + 1801, 2, true, true, doc(1)}).empty());
    CHECK(r->receive({3, first + 5401, 3, true, true, doc(3)}).empty());
    const auto events = r->finish();
    CHECK(events.size() == 5 && events[0].drop == AdmSerialDropReason::timestamp);
    CHECK(events[1].sequence == 65535 && events[1].count == 2 && events[1].timestamp == first);
    CHECK(events[3].kind == AdmSerialDeliveryKind::lost && events[3].sequence == 2 && events[3].count == 1);

    // A pulse at the start of every frame distinguishes the adjacent
    // samples sharing a tick. The two objects use opposite physical tracks.
    std::vector<float> audio(2 * 4 * count);
    for (unsigned i = 0; i < 4 * count; ++i) {
        audio[2 * i] = static_cast<float>(i + 1) / 16384;
        audio[2 * i + 1] = i % count ? 0.f : -1.f;
    }
    auto serial = AdmSerialReader::create({.sample_rate = hz, .channels = 2});
    for (const unsigned k : {0, 1, 3}) {
        const auto& d = events[k + 1];
        CHECK(d.document == doc(k) && d.pcm_start == begin + k * count && d.pcm_count == count && !d.realigned);
        CHECK(!k ? !d.pcm_skip : d.pcm_skip == (k == 3 ? count : 0));
        const auto h = serial->push(d.document);
        CHECK(h.status == (k == 3 ? AdmSerialStatus::resynchronised : AdmSerialStatus::presented));
        const auto scene = serial->read(audio.data() + 2 * (d.pcm_start - begin), d.pcm_count);
        CHECK(scene && scene->data().info.start_sample == 9 * hour + k * count &&
              scene->data().info.sample_count == count);
        const auto* pulse = scene->plane(serial->metadata()->elements.at(0).signal);
        const auto* ramp = scene->plane(serial->metadata()->elements.at(1).signal);
        CHECK(pulse && ramp);
        for (unsigned i = 0; i < count; ++i) {
            CHECK(pulse->samples[i] == (i ? 0.f : -1.f));
            CHECK(ramp->samples[i] == audio[2 * (k * count + i)]);
        }
    }
}

void receiver_anchor_overlap() {
    // A new flow starts one sample before the previous interval ends.
    // Samples 3839, 3840 and 3841 all map to the tick at wire wrap.
    constexpr auto origin = 36'000LL * 192'000;
    const auto other = [](unsigned k) { return edit(full(k), "0f3c2a7e", "1f3c2a7e"); };
    for (const auto tolerance : {0u, 1u}) {
        auto r = AdmSerialReceiver::create_with_clock(
            {.sample_rate = 192'000, .timestamp_bits = 16}, {90'000, 65'536 - 1800, 0});
        CHECK(r->receive({0, 65'536 - 1800, 0, true, true, frame(full(0))}).empty());
        CHECK(r->finish().at(0).pcm_count == 3840);
        r->set_frame_clock_anchor(origin, 3839, tolerance);
        const auto rejected = r->receive({1, 0, 1, true, true, other(0)}).at(0);
        CHECK(rejected.drop == AdmSerialDropReason::overlap && rejected.pcm_start == 3839);
        // The rejected document advances neither the recorded end nor
        // the pending offset. Tick 1800 alone would yield sample 7680.
        const auto next = r->receive({2, 1800, 2, true, true, other(1)}).at(0);
        CHECK(next.document == other(1) && next.pcm_start == 7679 && next.pcm_skip == 3839);
    }
}

void receiver_reanchor_divided() {
    // The recording changes programme during a gap. The new cue is
    // available before the final chunk of the old programme is released.
    auto r = AdmSerialReceiver::create({.sample_rate = rate, .timestamp_bits = 16});
    const auto parts = divided(full(0), {1}, 2);
    constexpr auto origin = 36'000LL * rate;
    constexpr auto first = 5 * 65536 + 22;
    r->set_frame_clock_anchor(origin, first - 1, 1);
    CHECK(r->receive({0, 22, 0, true, true, parts[0]}).empty());
    CHECK(r->finish().at(0).pcm_start == first);
    constexpr auto second = 14 * 65536 + 11;
    r->set_frame_clock_anchor(origin, second, 0);
    const auto tail = r->receive({1, 22, 1, true, true, parts[1]}).at(0);
    CHECK(tail.pcm_start == first && tail.pcm_count == frame_samples && !tail.realigned);
    const auto other = edit(full(0), "0f3c2a7e", "1f3c2a7e");
    const auto next = r->receive({2, 11, 2, true, true, other}).at(0);
    CHECK(next.document == other && next.timestamp == second && next.realigned);
    CHECK(next.pcm_skip == second - first - frame_samples);
    // A fresh cue moves this flow forward by one wrap. Successive
    // one-sample shifts follow the actual delivery, not the old cue.
    r->set_frame_clock_anchor(origin, second + 65536, 1);
    for (unsigned k : {1, 2}) {
        const auto text = edit(full(k), "0f3c2a7e", "1f3c2a7e");
        const auto moved = r->receive({2 + k, 11 + k * (frame_samples + 1), 2 + k, true, true, text}).at(0);
        CHECK(moved.document == text && moved.pcm_skip == (k == 1 ? 65537 : 1) && moved.realigned);
    }
    r->set_frame_clock_anchor(origin, 0, 0);
    r->set_frame_clock_tolerance(std::nullopt);
    r->set_frame_clock_tolerance(0);
    const auto plain = r->receive({5, 13 + 3 * frame_samples, 5, true, true, frame(full(3))}).at(0);
    CHECK(plain.pcm_start == second + 65536 + 3 * frame_samples + 2 && plain.pcm_skip == 0);
}

void receiver_recording_boundaries() {
    const AdmSerialReceiverOptions options{.sample_rate = rate, .timestamp_bits = 16};
    auto first = AdmSerialReceiver::create(options);
    const auto cut = divided(full(1), {1}, 2);
    CHECK(first->receive({42, 0, 600, true, true, frame(full(0))}).empty());
    CHECK(first->receive({43, frame_samples, 601, true, true, cut[0]}).empty());

    // The new 90 kHz clock starts one second after the first PCM end.
    // The unfinished static chunk and subsequent replay carry the same
    // wire timestamp on both captures.
    constexpr auto begin = rate + frame_samples;
    auto second = AdmSerialReceiver::create_with_clock(options, {90'000, frame_samples, begin});
    REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { second->resume_recording(*first); });
    const auto old = first->finish();
    CHECK(old.size() == 2 && old[0].pcm_count == frame_samples && !old[1].pcm_count);
    auto other_rate = AdmSerialReceiver::create({.sample_rate = 96'000});
    REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { other_rate->resume_recording(*first); });
    const auto partial = divided(full(2), {1}, 2);
    // Rejecting the old tail still leaves the first new frame exposed
    // to a cut through its own static metadata.
    auto tails = AdmSerialReceiver::create_with_clock(options, {90'000, frame_samples, begin});
    tails->resume_recording(*first);
    CHECK(tails->receive({43, frame_samples, 0, true, true, cut[1]}).empty());
    CHECK(tails->receive({44, frame_samples + 1800, 1, true, true, partial[1]}).empty());
    const auto skipped = tails->finish();
    CHECK(skipped.size() == 2 && skipped[0].drop == AdmSerialDropReason::damaged_frame &&
          skipped[1].drop == AdmSerialDropReason::damaged_frame);
    CHECK(tails->receive({45, frame_samples + 3600, 2, true, true, frame(full(3))}).at(0).pcm_skip ==
          rate + 2 * frame_samples);

    second->resume_recording(*first);
    CHECK(second->receive({43, frame_samples, 0, true, true, cut[1]}).empty());
    REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { second->resume_recording(*first); });
    first.reset();
    CHECK(second->receive({44, frame_samples + 1800, 1, true, true, partial[0]}).empty());
    // The missing final chunk leaves this segment without a completed
    // interval. Only its own static chunk can locate the next timestamp.
    CHECK(second->receive({46, frame_samples + 3600, 2, true, true, frame(full(3))}).empty());
    const auto joined = second->finish();
    CHECK(joined.size() == 4 && joined[0].drop == AdmSerialDropReason::damaged_frame);
    CHECK(joined[1].document == partial[0] && joined[1].pcm_start == begin + frame_samples && joined[1].realigned);
    CHECK(joined[2].kind == AdmSerialDeliveryKind::lost && joined[2].sequence == 45);
    CHECK(joined[3].counter == 4 && joined[3].pcm_start == begin + 2 * frame_samples &&
          joined[3].pcm_skip == rate + 2 * frame_samples && !joined[3].realigned);

    // A coarse tick covers the last sample of this interval and the
    // first of its successor. The measured cue chooses the former.
    constexpr auto end = begin + 3 * frame_samples;
    auto third = AdmSerialReceiver::create_with_clock(options, {24'000, 0, end});
    third->set_frame_clock_anchor(36'000LL * rate + 4 * frame_samples, end - 1, 0);
    third->resume_recording(*second);
    CHECK(third->receive({0, 0, 0, true, true, frame(full(4))}).empty());
    const auto rejected = third->finish().at(0);
    CHECK(rejected.drop == AdmSerialDropReason::overlap && rejected.pcm_start == end - 1);
    const auto retry = third->receive({1, 480, 1, true, true, frame(full(5))}).at(0);
    CHECK(retry.pcm_skip == frame_samples - 1 && retry.pcm_start == end + frame_samples - 1 && retry.realigned);
}

void receiver_long_gap() {
    // Keep just the first 20 ms and three frames nine hours later. Resume
    // with both chunks of a local snapshot on the same programme clock.
    constexpr unsigned gap_seconds = 9 * 3600, skipped = gap_seconds * 50 - 1;
    std::vector<std::string> docs{edit(local(full(0)), transport, split_transport)};
    for (unsigned k = 0; k < 3; ++k) {
        auto f = local(full(k));
        f.counter = gap_seconds * 50 + k + 1;
        auto updates = k ? std::vector{frame(f)} : divided(f, {1}, 2);
        updates.front().replace(updates.front().find(transport), transport.size(), split_transport);
        for (auto& doc : updates) {
            doc.replace(doc.find(time(10, k)), time(10, k).size(), time(19, k));
            docs.push_back(std::move(doc));
        }
    }
    // A relay spells the UUID in mixed case on the first resumed chunk.
    // Its flow clock and the pending static snapshot both span this change.
    constexpr auto spelling = "0F3C2A7E-6F8B-4C1D-9a51-2c7d3e4b5a60"sv;
    docs[1].replace(docs[1].find("0f3c2a7e"), spelling.size(), spelling);
    for (const auto hz : {44'100u, 192'000u}) {
        const auto count = hz / 50;
        const std::int64_t gap = std::int64_t{gap_seconds} * hz;
        // The two chunks after the gap share the same time.
        const auto since_resume = [](unsigned i) { return i > 2 ? i - 2 : 0; };
        const auto position = [&](unsigned i) { return i ? gap + since_resume(i) * count : 0; };
        // At hour six, both measured rates change by 100 ppm in opposite
        // directions. Recording B has an additional 40 ms before recovery.
        const auto capture = [&](bool b, std::int64_t origin, std::int64_t offset) {
            const std::int64_t six = 6 * 3600LL * hz;
            const AdmSerialReceiverOptions options{.sample_rate = hz, .sequence_bits = 32,
                                                   .timestamp_bits = b ? 16u : 32u};
            std::unique_ptr<AdmSerialReceiver> r;
            if (b) {
                // The logger only captures 16 wire bits once per hour.
                // Hourly drift fits within half a cycle, six hours do not.
                std::vector<AdmSerialClockReading> readings;
                auto tick = origin;
                for (int hour = 1; hour <= 12; ++hour) {
                    tick += hour <= 6 ? 324'016'200 : 323'983'800;
                    readings.push_back({static_cast<std::uint16_t>(tick), offset + hour * 3600LL * hz});
                }
                r = AdmSerialReceiver::create_with_clock_readings(options, {90'000, origin, offset}, readings, 16'200);
            } else {
                const AdmSerialClockPoint readings[]{{origin, offset}, {origin + 1'943'902'800, offset + six},
                                                      {origin + 3'888'000'000, offset + 2 * six}};
                r = AdmSerialReceiver::create_with_clock_points(options, readings);
            }
            r->set_frame_clock_tolerance(b ? 3600 : 0);
            const auto resumed_tick = origin + (b ? 2'916'048'600 + 3600 : 2'915'951'400);
            const auto stamp = [&](unsigned i) { return i ? resumed_tick + since_resume(i) * 1800 : origin; };
            for (unsigned i = 0; i < docs.size(); ++i) {
                const auto seq = UINT32_MAX - 1 + 2 * i + (i ? 2 * skipped : 0);
                const auto wire = b ? static_cast<std::uint16_t>(stamp(i)) : static_cast<std::uint32_t>(stamp(i));
                const std::string_view bytes(docs[i]);
                CHECK(r->receive({seq + 1, wire, i, false, true, bytes.substr(80)}).empty());
                CHECK(r->receive({seq, wire, i, true, false, bytes.substr(0, 80)}).empty());
            }
            auto events = r->finish();
            CHECK(events.size() == docs.size() + 1 && events[1].kind == AdmSerialDeliveryKind::lost);
            CHECK(events[1].count == 2 * skipped && events[1].sequence == 0);
            events.erase(events.begin() + 1);
            for (unsigned i = 0; i < events.size(); ++i) {
                const auto& d = events[i];
                const auto extra = b && i ? 2 * count : 0;
                CHECK(d.document == docs[i] && d.timestamp == stamp(i));
                CHECK(d.frame_start == 36'000LL * hz + position(i) && d.frame_samples == count);
                CHECK(d.pcm_start == offset + position(i) + extra && d.realigned == (b && i == 1));
                CHECK(d.pcm_count == (i == 1 ? 0 : count));
                if (i < 2) CHECK(!d.pcm_skip);
                else CHECK(d.pcm_skip == (i == 2 ? gap - count + extra : 0));
            }
            return events;
        };
        const auto a = capture(false, (std::int64_t{1} << 54) - 1201, -117);
        const auto b = capture(true, -3051, 207);
        // Generate the two sparse recordings by absolute sample number.
        const auto signal = [](std::int64_t n) { return static_cast<float>(n % 131071) / 131072.f; };
        for (const auto block : {137u, count}) {
            auto serial = AdmSerialReader::create({.sample_rate = hz, .transports = {{"TP_0001", 1}, {"TP_0002", 1}}});
            std::shared_ptr<const AdmMetadata> first;
            for (unsigned i = 0; i < docs.size(); ++i) {
                if (i == 4) serial->reset();
                const auto header = serial->push(a[i].document);
                if (i == 1) {
                    CHECK(header.status == AdmSerialStatus::partial && !serial->remaining());
                    CHECK(a[i].flow_id == spelling && header.header.flow_id == spelling);
                    continue;
                }
                CHECK(header.status == (i == 2 || i == 4 ? AdmSerialStatus::resynchronised : AdmSerialStatus::presented));
                CHECK(header.epoch == (i == 0 ? 0 : i == 4 ? 2 : 1) && header.header.start_sample == position(i));
                const auto meta = serial->metadata();
                CHECK(meta && meta->elements.size() == 2);
                if (!first) first = meta;
                CHECK(meta->elements == first->elements);
                const auto& one = meta->elements[0];
                const auto& two = meta->elements[1];
                CHECK(one.uid == "ATU_00000001" && one.transport_id == "TP_0002" && one.transport_track == 1 &&
                      one.physical_track == 2);
                CHECK(two.uid == "ATU_00000002" && two.transport_id == "TP_0001" && two.transport_track == 1 &&
                      two.physical_track == 1);
                std::vector<float> left(count), right(count);
                for (unsigned j = 0; j < count; ++j) {
                    left[j] = signal(a[i].pcm_start + j);
                    right[j] = -signal(b[i].pcm_start + j);
                }
                for (unsigned used = 0; used < count;) {
                    const auto next = position(i) + used;
                    const auto n = std::min(block, count - used);
                    const AdmTransportPcm inputs[]{
                        {"TP_0002", right.data() + used, next, header.epoch, hz, 1, n},
                        {"TP_0001", left.data() + used, next, header.epoch, hz, 1, count - used}};
                    const auto scene = serial->read_multi(inputs, count);
                    CHECK(scene && scene->data().info.start_sample == next && scene->data().info.epoch == header.epoch);
                    const auto* first_plane = scene->plane(one.signal);
                    const auto* second_plane = scene->plane(two.signal);
                    CHECK(scene->data().info.sample_count == n && first_plane && second_plane);
                    for (unsigned j = 0; j < n; ++j) {
                        CHECK(first_plane->samples[j] == -signal(next + 207 + (i ? 2 * count : 0) + j));
                        CHECK(second_plane->samples[j] == signal(next - 117 + j));
                    }
                    used += n;
                }
                CHECK(!serial->remaining());
            }
        }
    }
}

void receiver_clock_readings() {
    const AdmSerialReceiverOptions options{.sample_rate = rate, .timestamp_bits = 16};
    const AdmSerialMediaClock first{90'000, -10, 0};
    // Four samples advance the nominal clock by 7.5 ticks. The measured
    // tick at -2 is followed by a wrap to 6, both with zero tolerance.
    const AdmSerialClockReading ticks[]{{65'534, 4}, {6, 8}};
    auto r = AdmSerialReceiver::create_with_clock_readings(options, first, ticks, 0);
    CHECK(r->receive({1, 6, 0, true, true, frame(full(0))}).empty());
    CHECK(r->finish().at(0).pcm_start == 8);

    const auto reject = [&](AdmSerialMediaClock start, std::vector<AdmSerialClockReading> readings,
                            std::uint64_t tolerance) {
        REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader,
                [&] { (void)AdmSerialReceiver::create_with_clock_readings(options, start, readings, tolerance); });
    };
    reject({}, {{1, 1}}, 0);
    reject(first, {}, 0);
    reject(first, {{65'534, 4}}, 32'768);
    reject(first, {{32'766, 4}}, 32'767); // Half a cycle from the nominal prediction.
    reject(first, {{65'534, 4}, {0, 8}}, 5); // Counter reset six ticks away.
    reject(first, {{65'526, 4}}, 8); // Stalled media clock.
    reject(first, {{65'527, 0}}, 1); // Stalled PCM clock.
    reject({rate, INT64_MAX, 0}, {{0, 1}}, 0);
}

void receiver_media_boundaries() {
    AdmSerialReceiverOptions options{.sample_rate = rate, .timestamp_bits = 64};
    const AdmSerialClockObservation valid[]{{0, 1}, {2, 4}};
    for (const auto& invalid : std::vector<std::vector<AdmSerialClockObservation>>{
             {{1, 2}}, {{0, 0}, {1, 2}, {1, 3}}, {{0, 0}, {1, 2}, {2, 1}}}) {
        REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader,
                [&] { (void)AdmSerialReceiver::create_with_clock_traces(options, invalid, valid); });
        REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader,
                [&] { (void)AdmSerialReceiver::create_with_clock_traces(options, valid, invalid); });
    }
    REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader,
            [&] { (void)AdmSerialReceiver::create_with_clock(options, {}); });
    for (const AdmSerialClockPoint end : {AdmSerialClockPoint{0, 1}, {1, 0}, {-1, 1}, {1, -1}})
        REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader,
                [&] { (void)AdmSerialReceiver::create_with_clock_span(options, {}, end); });
    for (const auto& points : std::vector<std::vector<AdmSerialClockPoint>>{
             {}, {{1, 2}}, {{0, 0}, {1, 2}, {1, 3}}, {{0, 0}, {1, 2}, {2, 1}}})
        REJECTS(AdmErrorKind::invalid_argument, AdmStage::reader,
                [&] { (void)AdmSerialReceiver::create_with_clock_points(options, points); });
    const auto first = frame(full(0)), second = frame(full(1));
    // Both timestamps are half a sample behind. A change of sign around
    // the anchor must not insert a one-sample gap into continuous PCM.
    auto half = AdmSerialReceiver::create_with_clock(options, {96'000, 0, 0});
    CHECK(half->receive({1, UINT64_MAX, 0, true, true, first}).empty());
    CHECK(half->receive({2, 1919, 0, true, true, second}).empty());
    const auto continuous = half->finish();
    CHECK(continuous.size() == 2 && continuous[0].timestamp == -1 && continuous[0].pcm_start == 0);
    CHECK(continuous[1].pcm_start == frame_samples && continuous[1].pcm_skip == 0 && !continuous[1].realigned);

    // The difference of two valid host readings can extend below INT64_MIN.
    constexpr auto low = std::numeric_limits<std::int64_t>::min();
    auto anchored = AdmSerialReceiver::create({.sample_rate = rate, .timestamp_bits = 16});
    anchored->set_frame_clock_anchor(36'000LL * rate, low, 0);
    CHECK(anchored->receive({1, 0, 0, true, true, first}).empty());
    CHECK(anchored->finish().at(0).pcm_start == low);

    // A slower media clock permits a gap larger than int64_t even when
    // both PCM endpoints fit. Keep the last valid anchor for a retry.
    auto gap = AdmSerialReceiver::create_with_clock(options, {24'000, 0, low});
    CHECK(gap->receive({1, 0, 0, true, true, first}).empty());
    CHECK(gap->receive({2, (std::uint64_t{1} << 62) + 480, 0, true, true, second}).empty());
    CHECK(gap->receive({3, 480, 0, true, true, second}).empty());
    const auto delivered = gap->finish();
    CHECK(delivered.size() == 3 && delivered[0].pcm_start == low && delivered[1].drop == AdmSerialDropReason::invalid);
    CHECK(delivered[2].document == second && delivered[2].pcm_start == low + frame_samples && delivered[2].pcm_skip == 0);

    // Nearly full int64 spans put the two readings on opposite sides of
    // a half-sample boundary. Their rounded starts are exactly 960 apart.
    constexpr auto high = std::numeric_limits<std::int64_t>::max();
    const AdmSerialClockReading end[]{{high, high - 3}};
    const AdmSerialClockObservation media[]{{low, low}, {high, high}};
    const AdmSerialClockObservation samples[]{{low, low}, {high, high - 3}};
    auto receivers = std::array{
        AdmSerialReceiver::create_with_clock_readings(options, {rate, low, low}, end, 3),
        AdmSerialReceiver::create_with_clock_span(options, {low, low}, {high, high - 3}),
        AdmSerialReceiver::create_with_clock_traces(options, media, samples)};
    for (const auto& wide : receivers) {
        CHECK(wide->receive({1, UINT64_MAX, 0, true, true, first}).empty());
        CHECK(wide->receive({2, 960, 0, true, true, second}).empty());
        const auto rounded = wide->finish();
        CHECK(rounded.size() == 2 && rounded[0].pcm_start == -2 && rounded[1].pcm_start == 958);
        CHECK(rounded[1].pcm_skip == 0 && !rounded[1].realigned);
    }
}

void receiver_alignment() {
    // The media clock steps by 480 samples at frame 3 while the S-ADM clock
    // runs on: the host skips 480 samples and the metadata stays continuous.
    std::vector<Sent> docs;
    for (unsigned k = 0; k < frames; ++k) docs.push_back(sent(frame(full(k)), k, k >= 3 ? 480 : 0));
    Host stepped({}, [](unsigned k) { return std::int64_t{k} * frame_samples + (k >= 3 ? 480 : 0); });
    stepped.play(pieces(docs, 7, 400));
    stepped.finish();
    auto delivered = stepped.of(AdmSerialDeliveryKind::document);
    CHECK(delivered.size() == frames);
    for (unsigned k = 1; k < frames; ++k) {
        CHECK(delivered[k]->realigned == (k == 3) && delivered[k]->pcm_skip == (k == 3 ? 480 : 0));
        CHECK(stepped.headers[k].status == AdmSerialStatus::presented);
    }
    same(reference(), stepped.render.out);

    // A frame whose PCM would start inside its predecessor's, fragments of
    // one document on different timestamps, and an unreadable header are
    // dropped; the next full frame resynchronises.
    for (const auto fault : {0, 1, 2}) {
        auto changed = docs;
        for (unsigned k = 3; k < frames; ++k) changed[k].timestamp -= 480;
        if (fault == 0) changed[2].timestamp -= 480;
        if (fault == 2) changed[2].document.replace(changed[2].document.find("type=\"full\""), 11, "type=\"half\"");
        auto wire = pieces(changed, 7, 400);
        if (fault == 1)
            for (auto& p : wire)
                if (p.timestamp == changed[2].timestamp && !p.first) ++p.timestamp;
        Host host;
        host.play(wire);
        host.finish();
        const auto dropped = host.of(AdmSerialDeliveryKind::dropped);
        CHECK(dropped.size() == 1);
        CHECK(dropped[0]->drop == (fault == 0 ? AdmSerialDropReason::overlap
                                   : fault == 1 ? AdmSerialDropReason::timestamp
                                                : AdmSerialDropReason::invalid));
        CHECK(fault != 2 || dropped[0]->message.find("frame type") != std::string::npos);
        delivered = host.of(AdmSerialDeliveryKind::document);
        CHECK(delivered.size() == 5 && delivered[2]->counter == 4 && delivered[2]->pcm_skip == frame_samples);
        CHECK(host.headers[2].status == AdmSerialStatus::resynchronised && host.headers[2].epoch == 8);
    }
}

void receiver_resume_divided_clock() {
    // Start three PCM samples before the 90 kHz anchor. Lose the second
    // document (481 samples), then resume with an entire divided snapshot.
    Host host({.timestamp_bits = 16, .timeout = 2}, [](unsigned k) { return k * frame_samples; },
              AdmSerialMediaClock{90'000, 0, media_origin + 3});
    std::uint64_t sequence = 65534;
    const auto send = [&](const std::string& document, std::int64_t ticks) {
        host.send({sequence++, static_cast<std::uint64_t>(ticks), true, true, document}, host.now + 10);
    };
    const auto duration = [](const FrameText& f, unsigned count) {
        return edit(f, time(0, 1), std::to_string(count) + "S48000");
    };
    send(duration(full(0), 479), -6);
    ++sequence;
    auto restart = full(1);
    restart.counter = 3;
    restart.afe = static_elements() + channel(1, {1}, initial_block(1, 0)) + channel(2, {1}, initial_block(2, 0));
    for (const auto& doc : divided(restart, rotation(0))) send(doc, 1794);

    // Double the frame duration, then restart only the reader. The
    // transport clock and its track positions continue through the reset.
    for (unsigned k : {2u, 4u}) {
        if (k == 4) host.serial->reset();
        auto f = full(k);
        f.counter = k / 2 + 3;
        f.afe = static_elements() + channel(1, {k, k + 1}) + channel(2, {k, k + 1});
        send(duration(f, 1920), k * 1800 - 6);
    }
    host.finish();
    const auto lost = host.of(AdmSerialDeliveryKind::lost);
    CHECK(lost.size() == 1 && lost[0]->sequence == 65535 && lost[0]->count == 1);
    const auto delivered = host.of(AdmSerialDeliveryKind::document);
    CHECK(delivered.size() == 7 && host.of(AdmSerialDeliveryKind::dropped).empty());
    CHECK(delivered[0]->timestamp == -6 && delivered[0]->pcm_count == 479);
    CHECK(delivered[4]->pcm_skip == 481 &&
          delivered[4]->pcm_start == static_cast<std::int64_t>(media_origin) + frame_samples);
    CHECK(host.headers[4].status == AdmSerialStatus::resynchronised && host.headers[4].epoch == 8);
    CHECK(host.headers[5].status == AdmSerialStatus::presented && host.headers[5].epoch == 8);
    CHECK(host.headers[6].status == AdmSerialStatus::resynchronised && host.headers[6].epoch == 9);
    same(reference(frame_samples), host.render.out, frame_samples);
}

void receiver_divided_header_conflict() {
    // A 24 kHz tick covers two recording samples. A conflicting chunk can
    // keep the same wire timestamp even when its frame moves by one sample.
    constexpr std::uint64_t base = 65'535;
    constexpr auto origin = 36'000LL * rate;
    std::vector<Sent> capture{{frame(full(0)), base}};
    for (const auto& text : divided(full(1), {1, 2}, 3)) capture.push_back({text, base + 480});
    auto recovery = divided(full(2), {1}, 2);
    // Decimal and sample-count forms of the same times must agree.
    auto& tail = recovery.back();
    tail.replace(tail.find(time(10, 2)), time(10, 2).size(), std::to_string(origin + 2 * frame_samples) + "S48000");
    tail.replace(tail.find(time(0, 1)), time(0, 1).size(), "960S48000");
    for (const auto& text : recovery) capture.push_back({text, base + 960});
    std::vector<std::pair<std::string, unsigned>> clean{{frame(full(0)), 0}, {frame(full(2)), 2}};
    for (unsigned k = 3; k < frames; ++k) {
        clean.emplace_back(frame(intermediate(k)), k);
        capture.push_back({clean.back().first, base + k * 480});
    }
    const auto scenes = direct(clean);
    const auto expected = reference(2 * frame_samples);
    const auto conflict = [&](unsigned part, std::string_view from, std::string_view to) {
        auto docs = capture;
        auto& bad = docs.at(part).document;
        bad.replace(bad.find(from), from.size(), to);
        Host host({.timestamp_bits = 16}, [](unsigned k) { return k * frame_samples; },
                  AdmSerialMediaClock{24'000, base, media_origin});
        host.receiver->set_frame_clock_anchor(origin, media_origin, 0);
        host.play(pieces(docs, 65'534, 700));
        host.finish();

        const auto rejected = host.of(AdmSerialDeliveryKind::dropped);
        CHECK(rejected.size() == 4 - part && rejected.front()->drop == AdmSerialDropReason::invalid);
        CHECK(rejected.front()->chunk == part && !rejected.front()->pcm_count);
        if (part == 2) CHECK(rejected.back()->drop == AdmSerialDropReason::damaged_frame);
        const auto resumed = std::ranges::find_if(host.events,
            [](const auto& d) { return d.counter == 3 && d.pcm_count; });
        CHECK(resumed != host.events.end() && resumed->pcm_skip == frame_samples);
        CHECK(!resumed->realigned && resumed->pcm_start == media_origin + 2 * frame_samples);
        const auto sync = std::ranges::find(host.headers, AdmSerialStatus::resynchronised, &AdmSerialFrame::status);
        CHECK(sync != host.headers.end() && sync->header.counter == 3);
        CHECK(host.scenes == scenes);
        same(expected, host.render.out, 2 * frame_samples);
    };
    conflict(3, time(0, 1), "01:00:00.00000");
    conflict(3, time(10, 1), std::to_string(origin + frame_samples - 1) + "S48000");
    conflict(2, R"(numMetadataChunks="3")", R"(numMetadataChunks="2")");
    conflict(2, R"(type="divided")", R"(type="divided" timeReference="local")");
}

void receiver_retransmitted_chunks() {
    // Each retransmission has fresh sequence numbers. Its XML still
    // identifies a known chunk even if its two wire timestamps disagree.
    std::vector<Piece> wire;
    const auto send = [&](const std::string& doc, unsigned k, bool mixed = false) {
        const auto stamp = media_origin + k * frame_samples;
        wire.push_back({wire.size(), stamp, true, false, doc.substr(0, 40)});
        wire.push_back({wire.size(), stamp + mixed, false, true, doc.substr(40)});
    };
    const auto good = divided(full(1), {1, 2}, 3);
    send(frame(full(0)), 0);
    send(good[0], 1);
    send(good[0], 1, true);
    send(good[1], 1);
    send(good[0], 1, true);
    // Even a consistent timestamp can put the replay's PCM end out of range.
    wire.push_back({wire.size(), std::numeric_limits<std::int64_t>::max(), true, true, good[0]});
    send(good[2], 1);
    send(frame(full(2)), 2);

    // A stale copy must leave the newer frame's damage in place.
    auto bad = divided(full(3), {1}, 2);
    bad[0].replace(bad[0].find("0f3c2a7e"), 8, "0F3C2A7E");
    send(bad[0], 3, true);
    send(good[0], 1, true);
    send(bad[1], 3);
    send(frame(full(4)), 4);
    send(frame(intermediate(5)), 5);
    Host host({.timestamp_bits = 64});
    host.play(wire);
    host.finish();

    const auto drops = host.of(AdmSerialDeliveryKind::dropped);
    CHECK(drops.size() == 6);
    for (unsigned i : {0, 1, 2, 4})
        CHECK(drops[i]->drop == AdmSerialDropReason::repeated && drops[i]->counter == 2 && drops[i]->chunk == 1);
    CHECK(drops[3]->drop == AdmSerialDropReason::timestamp && drops[3]->counter == 4);
    CHECK(drops[5]->drop == AdmSerialDropReason::damaged_frame && drops[5]->counter == 4);
    const auto delivered = host.of(AdmSerialDeliveryKind::document);
    CHECK(delivered.at(3)->pcm_count == frame_samples && delivered.at(4)->pcm_skip == 0);
    CHECK(delivered.at(5)->pcm_skip == frame_samples && host.headers.at(5).status == AdmSerialStatus::resynchronised);
    CHECK(host.scenes == direct({{frame(full(0)), 0}, {frame(full(1)), 1}, {frame(full(2)), 2},
                                 {frame(full(4)), 4}, {frame(intermediate(5)), 5}}));
    same(reference(4 * frame_samples), host.render.out, 4 * frame_samples);
}

void receiver_replay_after_gap() {
    // The recorder swaps the two physical inputs at frame 2. Only its
    // static chunk carries the new track assignments. Old chunks arrive
    // on fresh sequence numbers between the handoff and the dynamic chunk.
    const auto first = divided(full(0), {1}, 2);
    const auto expected = reference();
    enum class Fault { none, missing, unreadable };
    for (const auto [fault, restart] : {std::pair{Fault::none, false}, {Fault::missing, false},
                                         {Fault::unreadable, false}, {Fault::none, true}, {Fault::missing, true}}) {
        const bool lost = fault != Fault::none;
        Host host({.sequence_bits = 8, .timestamp_bits = 16, .timeout = 4},
                  [](unsigned k) { return k * frame_samples; }, AdmSerialMediaClock{90'000, 65'535, media_origin});
        host.receiver->set_frame_clock_tolerance(0);
        std::uint64_t sequence = 253;
        for (unsigned k = 0; k < frames; ++k) {
            auto docs = divided(full(k), {1}, 2);
            if (k) {
                auto& mapping = docs.front();
                std::swap(mapping.at(mapping.find("trackID=\"1\"") + 9), mapping.at(mapping.find("trackID=\"2\"") + 9));
                for (auto i = k * frame_samples * 2; i < (k + 1) * frame_samples * 2; i += 2)
                    std::swap(host.media[i], host.media[i + 1]);
            }
            if (restart && k == 1) {
                // The recorder restarted. Its first sequence number may
                // repeat, so a lost static chunk leaves no numeric gap.
                host.finish();
                auto next = AdmSerialReceiver::create_with_clock(
                    {.sample_rate = rate, .sequence_bits = 8, .timestamp_bits = 16, .timeout = 4},
                    {96'000, 0, media_origin + frame_samples});
                next->resume_recording(*host.receiver);
                host.receiver = std::move(next);
                host.now = -10;
                sequence = 253;
            }
            const auto stamp = restart && k ? (k - 1) * 1920ull : 65'535ull + k * 1800;
            if (k == 1 && fault == Fault::missing) ++sequence;
            else if (k == 1 && fault == Fault::unreadable)
                host.send({sequence++, stamp, true, true, "<frame"}, host.now + 10);
            else host.send({sequence++, stamp, true, true, docs.front()}, host.now + 10);
            if (k == 1) {
                host.send({sequence++, 65'535, true, true, first.back()}, host.now + 10);
                host.send({sequence++, 65'535, true, false, first.front().substr(0, 128)}, host.now + 10);
                host.send({sequence++, 0, false, true, first.front().substr(128)}, host.now + 10);
                // An unreadable replay cannot identify the missing frame.
                if (lost) host.send({sequence++, 65'535, true, true, "<frame"}, host.now + 10);
            }
            host.send({sequence++, stamp, true, true, docs.back()}, host.now + 10);
        }
        host.finish();
        const auto drops = host.of(AdmSerialDeliveryKind::dropped);
        const unsigned replay = fault == Fault::unreadable;
        CHECK(drops.size() == replay + (lost ? 4 : 2));
        CHECK(drops[replay]->drop == AdmSerialDropReason::repeated &&
              drops[replay + 1]->drop == AdmSerialDropReason::repeated);
        if (lost) CHECK(drops[replay + 2]->drop == AdmSerialDropReason::invalid &&
                        drops.back()->drop == AdmSerialDropReason::damaged_frame && drops.back()->counter == 2);
        CHECK(host.of(AdmSerialDeliveryKind::lost).size() == (fault == Fault::missing && !restart ? 1 : 0));
        const auto& resumed = *host.of(AdmSerialDeliveryKind::document).at(3);
        CHECK(resumed.counter == (lost ? 3 : 2) && resumed.pcm_skip == (lost ? frame_samples : 0) &&
              !resumed.realigned);
        if (restart) CHECK(resumed.timestamp == (lost ? 1920 : 0));
        CHECK(host.headers.back().epoch == (lost ? 8 : 7));
        CHECK(host.serial->metadata()->elements.at(0).physical_track == 1);
        for (unsigned i = frame_samples; i < 2 * frame_samples; ++i) CHECK(host.render.out.written[i] == !lost);
        same(expected, host.render.out, lost ? 2 * frame_samples : 0);
    }
}

void receiver_divided() {
    // A2.3's chunks over the wire. Losing frame 3's static chunk 3 whole
    // marks the frame: its last chunk would otherwise combine with the copy
    // of chunk 3 kept from frame 0. Frame 4 waits; frame 5 sends every
    // static chunk with initialization blocks and resynchronises.
    auto mid = full(5);
    mid.afe = static_elements() + channel(1, {5}, initial_block(1, 4)) + channel(2, {5}, initial_block(2, 4));
    std::vector<Sent> docs;
    std::vector<std::pair<std::string, unsigned>> chunks;
    for (unsigned k = 0; k < frames; ++k)
        for (const auto& doc : k == 5 ? divided(mid, rotation(0)) : divided(full(k), rotation(k))) {
            docs.push_back(sent(doc, k));
            chunks.emplace_back(doc, k);
        }
    auto wire = pieces(docs, 40000, 300);
    const auto chunk3 = docs[std::size_t(std::ranges::find_if(docs, [](const Sent& s) {
                                             return s.timestamp == media_origin + 3 * frame_samples;
                                         }) - docs.begin())].document;
    CHECK(chunk3.find("FF_00000004_03") != std::string::npos);
    std::vector<Piece> order;
    std::uint64_t removed = 0;
    for (const auto& p : wire) {
        if (p.timestamp == media_origin + 3 * frame_samples && removed < 1 + chunk3.size() / 300) {
            ++removed;
            continue;
        }
        order.push_back(p);
    }
    AdmSerialReceiverOptions options;
    options.timeout = 100;
    Host host(options);
    host.play(order);
    host.finish();
    const auto lost = host.of(AdmSerialDeliveryKind::lost);
    CHECK(lost.size() == 1 && lost[0]->count == removed);
    const auto dropped = host.of(AdmSerialDeliveryKind::dropped);
    CHECK(dropped.size() == 1 && dropped[0]->drop == AdmSerialDropReason::damaged_frame);
    CHECK(dropped[0]->counter == 4 && dropped[0]->chunk == 4u);
    AdmSerialFrame last4, last5;
    for (const auto& h : host.headers) {
        if (h.header.counter == 5) last4 = h;
        if (h.header.counter == 6) last5 = h;
    }
    CHECK(last4.status == AdmSerialStatus::waiting && last4.epoch == 8);
    CHECK(last5.status == AdmSerialStatus::resynchronised && last5.epoch == 8);
    same(reference(5 * frame_samples), host.render.out, 5 * frame_samples);
    std::vector<std::pair<std::string, unsigned>> kept;
    for (const auto& c : chunks)
        if (c.second != 3) kept.push_back(c);
    CHECK(host.scenes == direct(kept));

    // If the first fragment has the wrong timestamp, the final chunk
    // still belongs to the same damaged frame by flow and frame counter.
    auto mixed = wire;
    auto& head = *std::ranges::find_if(mixed, [](const Piece& p) {
        return p.timestamp == media_origin + 3 * frame_samples;
    });
    CHECK(head.first && !head.last);
    ++head.timestamp;
    Host skewed_static;
    skewed_static.play(mixed);
    skewed_static.finish();
    const auto rejected = skewed_static.of(AdmSerialDeliveryKind::dropped);
    CHECK(rejected.size() == 2 && rejected[0]->drop == AdmSerialDropReason::timestamp &&
          rejected[1]->drop == AdmSerialDropReason::damaged_frame);
    CHECK(skewed_static.scenes == host.scenes);
    CHECK(skewed_static.headers.back().status == AdmSerialStatus::resynchronised);

    // A repeated chunk inside a frame is dropped and the frame stays whole.
    docs.insert(docs.begin() + 1, docs[0]);
    Host repeated;
    repeated.play(pieces(docs, 0, 300));
    repeated.finish();
    const auto again = repeated.of(AdmSerialDeliveryKind::dropped);
    CHECK(again.size() == 1 && again[0]->drop == AdmSerialDropReason::repeated && again[0]->chunk == 1u);
    CHECK(again[0]->timestamp == media_origin && again[0]->pcm_start == media_origin);
    for (const auto& h : repeated.headers)
        CHECK(h.status == AdmSerialStatus::partial || h.status == AdmSerialStatus::presented);

    // A last chunk on another timestamp than its frame's static chunk is
    // dropped; the frame never completes and frame 3 waits.
    docs.clear();
    for (unsigned k = 0; k < 4; ++k)
        for (const auto& doc : divided(full(k), rotation(k))) docs.push_back(sent(doc, k));
    const auto skew = std::ranges::find_if(docs, [](const Sent& s) {
        return s.document.find("FF_00000003_04") != std::string::npos;
    });
    ++skew->timestamp;
    Host skewed;
    skewed.play(pieces(docs, 0, 300));
    skewed.finish();
    const auto mismatch = skewed.of(AdmSerialDeliveryKind::dropped);
    CHECK(mismatch.size() == 1 && mismatch[0]->drop == AdmSerialDropReason::timestamp);
    CHECK(mismatch[0]->counter == 3 && mismatch[0]->chunk == 4u);
    CHECK(skewed.headers.back().header.counter == 4 && skewed.headers.back().status == AdmSerialStatus::waiting);
}

} // namespace

int main() {
    try {
        full_flow();
        sample_count_clock();
        intermediate_flow();
        offset_updates();
        namespaced_mixed_flow();
        joins_and_resynchronises();
        initialization_blocks();
        changes_and_expiry();
        snapshot_history();
        shared_channel_predecessor();
        bounded_history();
        expired_mapping();
        independent_clocks();
        transport_selection();
        validate_ids();
        rejects_frames();
        local_time_reference();
        local_rebinding();
        divided_frames();
        scheduled_chunks();
        file_binding();
        file_catalogue();
        interrupted_divided_frame();
        divided_failures();
        options_and_limits();
        receiver_reorders();
        receiver_losses();
        receiver_bounds();
        receiver_deadlines();
        receiver_counter_edges();
        receiver_media_clock();
        receiver_coarse_media_clock();
        receiver_clock_span();
        receiver_clock_points();
        receiver_clock_traces();
        receiver_clock_readings();
        receiver_frame_clock_tolerance();
        receiver_frame_clock_anchor();
        receiver_anchor_overlap();
        receiver_reanchor_divided();
        receiver_recording_boundaries();
        receiver_long_gap();
        receiver_media_boundaries();
        receiver_alignment();
        receiver_resume_divided_clock();
        receiver_divided_header_conflict();
        receiver_retransmitted_chunks();
        receiver_replay_after_gap();
        receiver_divided();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
