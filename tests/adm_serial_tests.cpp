// SPDX-License-Identifier: Apache-2.0
#include "ooa/adm_serial.hpp"
#if OOA_TEST_ADM_RENDERER
#include "ooa/renderer.hpp"
#endif

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <iostream>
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

std::string block(unsigned channel, unsigned k) {
    const int azimuth = channel == 1 ? -30 + 12 * static_cast<int>(k) : 40 - 10 * static_cast<int>(k);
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

std::string static_elements() {
    std::string text = "<audioProgramme audioProgrammeID=\"APR_1001\" audioProgrammeName=\"p\" "
                       "start=\"10:00:00.00000\"><audioContentIDRef>ACO_1001</audioContentIDRef></audioProgramme>" +
                       content();
    for (const std::string n : {"1", "2"}) {
        text += "<audioObject audioObjectID=\"AO_100" + n + "\" audioObjectName=\"o" + n +
                "\"><audioPackFormatIDRef>AP_0003100" + n + "</audioPackFormatIDRef><audioTrackUIDRef>ATU_0000000" +
                n + "</audioTrackUIDRef></audioObject><audioPackFormat audioPackFormatID=\"AP_0003100" + n +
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

} // namespace

int main() {
    try {
        full_flow();
        intermediate_flow();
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
        divided_frames();
        divided_failures();
        options_and_limits();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
