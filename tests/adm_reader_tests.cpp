// SPDX-License-Identifier: Apache-2.0
#include "ooa/adm_reader.hpp"
#if OOA_TEST_ADM_RENDERER
#include "ooa/renderer.hpp"
#endif

#include <array>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <limits>
#include <new>
#include <random>
#include <span>
#include <sstream>
#include <utility>

namespace {
thread_local bool fail_next_allocation{};
}

void* operator new(std::size_t size) {
    if (std::exchange(fail_next_allocation, false)) throw std::bad_alloc();
    if (auto* allocation = std::malloc(size ? size : 1)) return allocation;
    throw std::bad_alloc();
}

void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* allocation) noexcept { std::free(allocation); }
void operator delete[](void* allocation) noexcept { ::operator delete(allocation); }
void operator delete(void* allocation, std::size_t) noexcept { ::operator delete(allocation); }
void operator delete[](void* allocation, std::size_t) noexcept { ::operator delete(allocation); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(size);
    } catch (...) {
        return nullptr;
    }
}
void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept { return ::operator new(size, tag); }
void operator delete(void* allocation, const std::nothrow_t&) noexcept { ::operator delete(allocation); }
void operator delete[](void* allocation, const std::nothrow_t&) noexcept { ::operator delete(allocation); }

namespace {

using namespace ooa;
using namespace std::string_view_literals;

void check(bool condition, const char* description, int line) {
    if (!condition) throw std::runtime_error("line " + std::to_string(line) + ": " + description);
}
#define CHECK(...) check(static_cast<bool>((__VA_ARGS__)), #__VA_ARGS__, __LINE__)

void put(std::string& bytes, std::uint64_t value, unsigned width) {
    for (unsigned i = 0; i < width; ++i) {
        bytes.push_back(static_cast<char>(value >> (8 * i)));
    }
}

std::string chunk(std::string_view id, std::string_view payload, std::optional<std::uint32_t> size = {}) {
    std::string bytes(id);
    put(bytes, size.value_or(static_cast<std::uint32_t>(payload.size())), 4);
    bytes.append(payload);
    if (payload.size() % 2 != 0) bytes.push_back('\0');
    return bytes;
}

std::string riff(std::string_view id, std::string_view contents, std::optional<std::uint32_t> size = {}) {
    std::string bytes(id);
    put(bytes, size.value_or(static_cast<std::uint32_t>(4 + contents.size())), 4);
    return bytes.append("WAVE").append(contents);
}

std::string format(unsigned channels) {
    std::string fmt;
    put(fmt, 1, 2);
    put(fmt, channels, 2);
    put(fmt, 48000, 4);
    put(fmt, 48000 * channels * 2, 4);
    put(fmt, channels * 2, 2);
    put(fmt, 16, 2);
    return chunk("fmt ", fmt);
}

std::string pcm(std::span<const std::int16_t> samples) {
    std::string bytes;
    for (const auto sample : samples) put(bytes, static_cast<std::uint16_t>(sample), 2);
    return bytes;
}

std::string row(unsigned track, std::string_view uid, std::string_view reference, std::string_view pack) {
    std::string bytes;
    put(bytes, track, 2);
    return bytes.append(uid).append(reference).append(pack).append(1, '\0');
}

std::string chna(unsigned tracks, unsigned uids, std::string_view rows = {}) {
    std::string bytes;
    put(bytes, tracks, 2);
    put(bytes, uids, 2);
    return chunk("chna", bytes.append(rows));
}

constexpr std::array<std::int16_t, 8> stereo_words{8192, -16384, 4096, -8192, -8192, 16384, -4096, 8192};
constexpr std::array<float, 4> left{.25f, .125f, -.25f, -.125f};
constexpr std::array<float, 4> right{-.5f, -.25f, .5f, .25f};

std::string stereo_chna() {
    return chna(2, 2, row(2, "ATU_00000009", "AT_00010002_01", "AP_00010002") +
                      row(1, "ATU_0000000A", "AT_00010001_01", "AP_00010002"));
}

std::string stereo_file(std::string_view metadata, std::span<const std::int16_t> samples = stereo_words) {
    return riff("RIFF", format(2) + chunk("data", pcm(samples)) + std::string(metadata));
}

std::string stereo_bw64_header(std::uint64_t data_bytes, std::size_t trailing_bytes) {
    constexpr auto sentinel = std::numeric_limits<std::uint32_t>::max();
    const auto fmt = format(2);
    const auto pcm_offset = 12 + 36 + fmt.size() + 8;
    std::string ds64;
    put(ds64, pcm_offset + data_bytes + trailing_bytes - 8, 8);
    put(ds64, data_bytes, 8);
    put(ds64, data_bytes / 4, 8);
    put(ds64, 0, 4);
    return riff("BW64", chunk("ds64", ds64) + fmt + chunk("data", "", sentinel), sentinel);
}

constexpr auto invalid_axml = R"(<ebuCoreMain><coreMetadata><format><audioFormatExtended version="ITU-R_BS.2076-2">
<audioObject audioObjectID="AO_1001" audioObjectName="o"><gain>1.5tail</gain></audioObject>
</audioFormatExtended></format></coreMetadata></ebuCoreMain>)"sv;

// XML order, programme IDs, CHNA order and physical track numbers differ.
// AO_1001 occurs twice and shares the same object PCM, with original endpoints
// at 1.25 and 3.75 samples. The other programme has one explicit silent slot.
constexpr auto authored_axml = R"(<audioFormatExtended version="ITU-R_BS.2076-2">
<audioProgramme audioProgrammeID="APR_1002" audioProgrammeName="Bed" start="01:00:01.00000" end="01:00:01.00002S48000">
  <audioContentIDRef>ACO_1002</audioContentIDRef>
</audioProgramme>
<audioProgramme audioProgrammeID="APR_1001" audioProgrammeName="Point" start="01:00:00.00000" end="01:00:00.00008S48000">
  <audioContentIDRef>ACO_1001</audioContentIDRef>
</audioProgramme>
<audioContent audioContentID="ACO_1001" audioContentName="Point">
  <audioObjectIDRef>AO_1001</audioObjectIDRef><audioObjectIDRef>AO_1001</audioObjectIDRef>
</audioContent>
<audioContent audioContentID="ACO_1002" audioContentName="Bed"><audioObjectIDRef>AO_1002</audioObjectIDRef></audioContent>
<audioObject audioObjectID="AO_1001" audioObjectName="Point" start="00:00:00.000005S192000" duration="00:00:00.00005S96000">
  <audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef><audioTrackUIDRef>ATU_00000002</audioTrackUIDRef>
</audioObject>
<audioObject audioObjectID="AO_1002" audioObjectName="Bed">
  <audioPackFormatIDRef>AP_00010002</audioPackFormatIDRef>
  <audioTrackUIDRef>ATU_00000001</audioTrackUIDRef><audioTrackUIDRef>ATU_00000000</audioTrackUIDRef>
</audioObject>
<audioPackFormat audioPackFormatID="AP_00031001" audioPackFormatName="Point">
  <audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>
</audioPackFormat>
<audioChannelFormat audioChannelFormatID="AC_00031001" audioChannelFormatName="Point">
  <audioBlockFormat audioBlockFormatID="AB_00031001_00000001" rtime="00:00:00.00000" duration="00:00:00.00000">
    <position coordinate="azimuth">30</position><position coordinate="elevation">0</position>
  </audioBlockFormat>
  <audioBlockFormat audioBlockFormatID="AB_00031001_00000002" rtime="00:00:00.00000" duration="00:00:00.00005S96000">
    <position coordinate="azimuth">-30</position><position coordinate="elevation">0</position>
  </audioBlockFormat>
</audioChannelFormat>
</audioFormatExtended>)"sv;

std::string authored_chna() {
    return chna(2, 2, row(2, "ATU_00000002", "AC_00031001_00", "AP_00031001") +
                      std::string(40, '\0') +
                      row(1, "ATU_00000001", "AC_00010001_00", "AP_00010002"));
}

std::unique_ptr<AdmReader> open(std::string bytes, AdmReaderOptions options = {}) {
    return AdmReader::open(std::make_unique<std::istringstream>(std::move(bytes)), std::move(options));
}

template <class Operation>
AdmDiagnostic rejects(AdmErrorKind kind, AdmStage stage, Operation operation) {
    try {
        operation();
    } catch (const AdmReaderError& error) {
        const auto& diagnostic = error.diagnostic();
        if (diagnostic.kind != kind || diagnostic.stage != stage) {
            throw std::runtime_error(std::string("unexpected ADM diagnostic: ") + error.what());
        }
        return diagnostic;
    }
    throw std::runtime_error("operation accepted an invalid input or request");
}

void common_and_lifetime() {
    const auto bytes = stereo_file(stereo_chna());
    auto reader = open(bytes, {.epoch = 7});
    const auto metadata = reader->metadata();
    const auto frame = reader->read(20);
    auto other = open(bytes, {.epoch = 8});
    CHECK(other->position() == 0 && other->read(1)->data().info.epoch == 8);
    CHECK(frame && reader->position() == 4 && other->position() == 1);
    CHECK(!reader->read(1));
    reader->seek(4, 11);
    CHECK(reader->position() == 4 && !reader->read(1));
    reader->seek(1, 12);
    const auto suffix = reader->read(2);
    CHECK(suffix->data().info.epoch == 12 && suffix->data().info.start_sample == 1);
    CHECK(suffix->plane(SignalId(1))->samples == std::vector<float>{.125f, -.25f});
    CHECK(reader->metadata() == metadata);
    reader.reset();

    CHECK(metadata->source_frames == 4 && metadata->readable_frames == 4);
    CHECK(metadata->sample_rate == 48000 && metadata->channels == 2 && metadata->bits_per_sample == 16);
    CHECK(!metadata->selected_programme && metadata->programmes.empty() && !metadata->axml);
    CHECK(!metadata->declared_programme_frames && !metadata->explicit_version);
    CHECK(metadata->elements.size() == 2 && frame->data().elements.size() == 2);
    CHECK(metadata->elements[0].physical_track == 1 && metadata->elements[0].chna_row == 1);
    CHECK(metadata->elements[1].physical_track == 2 && metadata->elements[1].chna_row == 0);
    const auto& front = std::get<AdmDirectSpeaker>(frame->data().elements[0].content);
    CHECK(front.signal == SignalId(1) && front.position.azimuth == 30);
    CHECK(frame->data().info.epoch == 7 && frame->data().info.start_sample == 0);
    CHECK(frame->plane(SignalId(1))->samples == std::vector(left.begin(), left.end()));
    CHECK(frame->plane(SignalId(2))->samples == std::vector(right.begin(), right.end()));

#if OOA_TEST_ADM_RENDERER
    auto renderer = EarRenderer::create(make_layout(LayoutPreset::stereo), 48000, 7);
    CHECK(renderer.renderer);
    const auto rendered = renderer.renderer->process(*frame);
    CHECK(rendered.audio && rendered.audio->planes.size() == 2);
    CHECK(rendered.audio->planes[0] == std::vector(left.begin(), left.end()));
    CHECK(rendered.audio->planes[1] == std::vector(right.begin(), right.end()));
#endif
}

void unassigned_tracks_and_versions() {
    const std::string pack = "AP_00010002", unused_uid = "ATU_00000040";
    const auto channel_rows = row(1, "ATU_00000001", "AT_00010001_01", pack) +
                              row(2, "ATU_00000002", "AT_00010002_01", pack);
    const auto unused = row(3, unused_uid, "AT_00000000_00", pack);
    const auto make_xml = [&](std::string_view version, std::string_view processing, bool select_unused) {
        std::string xml = "<audioFormatExtended";
        if (!version.empty()) xml += " version='ITU-R_BS.2076-" + std::string(version) + "'";
        xml += "><audioProgramme audioProgrammeID='APR_1001' audioProgrammeName='Stereo'>"
               "<audioContentIDRef>ACO_1001</audioContentIDRef></audioProgramme>"
               "<audioContent audioContentID='ACO_1001' audioContentName='Main'>"
               "<audioObjectIDRef>AO_1001</audioObjectIDRef></audioContent>"
               "<audioObject audioObjectID='AO_1001' audioObjectName='Stereo'>\n";
        xml.append(processing);
        xml += "<audioPackFormatIDRef>" + pack + "</audioPackFormatIDRef>"
               "<audioTrackUIDRef>ATU_00000001</audioTrackUIDRef><audioTrackUIDRef>" +
               (select_unused ? unused_uid : "ATU_00000002") + "</audioTrackUIDRef></audioObject>";
        return xml + "<audioTrackUID UID='" + unused_uid + "'><audioTrackFormatIDRef>AT_00000000_00"
                     "</audioTrackFormatIDRef></audioTrackUID></audioFormatExtended>";
    };
    const auto file = [&](const std::string& xml, std::string_view assignments) {
        const std::array<std::int16_t, 6> words{16384, 8192, 12345, -8192, -4096, -12345};
        return riff("RIFF", format(3) + std::string(assignments) + (xml.empty() ? "" : chunk("axml", xml)) +
                            chunk("data", pcm(words)));
    };
    const auto mixed = chna(3, 3, unused + channel_rows);
    const auto check_scene = [&](const std::string& xml, bool muted) {
        auto reader = open(file(xml, mixed));
        CHECK(reader->metadata()->elements.size() == 2);
        auto frame = reader->read(10);
        CHECK(frame->data().planes.size() == 2 && frame->data().info.sample_count == 2);
        const std::vector<float> l{.5f, -.25f}, r{.25f, -.125f};
        CHECK(frame->plane(SignalId(1))->samples == l && frame->plane(SignalId(2))->samples == r);
        CHECK(reader->metadata()->elements[0].chna_row == 1 && reader->metadata()->elements[1].chna_row == 2);
        for (const auto& element : frame->data().elements)
            CHECK(std::get<AdmDirectSpeaker>(element.content).gain == (muted ? 0. : 1.));
#if OOA_TEST_ADM_RENDERER
        auto renderer = EarRenderer::create(make_layout(LayoutPreset::stereo), 48000, frame->data().info.epoch);
        const auto rendered = renderer.renderer->process(*frame);
        const std::vector<float> zeros(2, 0.f);
        CHECK(rendered.audio && rendered.audio->planes[0] == (muted ? zeros : l) &&
              rendered.audio->planes[1] == (muted ? zeros : r));
#endif
    };
    check_scene("", false);
    for (const auto* version : {"", "0", "1"}) {
        check_scene(make_xml(version, "", false), false);
        const auto bad = rejects(AdmErrorKind::invalid_data, AdmStage::xml, [&] {
            open(file(make_xml(version, "<mute>1</mute>", false), mixed));
        });
        CHECK(bad.xml_line == 2 && bad.message.find("AO_1001/mute") != std::string::npos);
    }
    for (const auto* version : {"2", "3"}) {
        check_scene(make_xml(version, "<mute>1</mute>", false), true);
        check_scene(make_xml(version, "<gain>1</gain><mute>0</mute>", false), false);
    }
    auto selected = rejects(AdmErrorKind::invalid_data, AdmStage::binding, [&] {
        open(file(make_xml("1", "", true), mixed));
    });
    CHECK(selected.chna_row == 0 && selected.message.find(unused_uid) != std::string::npos);
    auto empty = open(file("", chna(1, 1, unused)));
    const auto frame = empty->read(2);
    CHECK(empty->metadata()->elements.empty() && frame->data().info.sample_count == 2 &&
          frame->data().elements.empty() && frame->data().planes.empty());
}

void shared_position_offsets() {
    // Two content paths share one object and one source on the second track.
    // The first path overrides the azimuth. Both inherit the elevation offset.
    const auto xml = R"(<audioFormatExtended version="ITU-R_BS.2076-3">
<audioProgramme audioProgrammeID="APR_1001" audioProgrammeName="Both">
  <audioContentIDRef>ACO_1001</audioContentIDRef><audioContentIDRef>ACO_1002</audioContentIDRef>
</audioProgramme>
<audioContent audioContentID="ACO_1001" audioContentName="Left">
  <audioObjectIDRef>AO_1001</audioObjectIDRef><alternativeValueSetIDRef>AVS_1001_0001</alternativeValueSetIDRef>
</audioContent>
<audioContent audioContentID="ACO_1002" audioContentName="Right">
  <audioObjectIDRef>AO_1001</audioObjectIDRef>
</audioContent>
<audioObject audioObjectID="AO_1001" audioObjectName="Shared" interact="1">
  <audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef><audioTrackUIDRef>ATU_00000002</audioTrackUIDRef>
  <audioObjectInteraction onOffInteract="0" positionInteract="1">
    <positionInteractionRange coordinate="azimuth" bound="min">-40</positionInteractionRange>
    <positionInteractionRange coordinate="azimuth" bound="max">20</positionInteractionRange>
  </audioObjectInteraction>
  <positionOffset coordinate="azimuth">-60</positionOffset><positionOffset coordinate="elevation">-5</positionOffset>
  <alternativeValueSet alternativeValueSetID="AVS_1001_0001">
    <positionOffset coordinate="azimuth">50</positionOffset><gain>0.5</gain>
  </alternativeValueSet>
</audioObject>
<audioPackFormat audioPackFormatID="AP_00031001" audioPackFormatName="Point">
  <audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>
</audioPackFormat>
<audioChannelFormat audioChannelFormatID="AC_00031001" audioChannelFormatName="Point">
  <audioBlockFormat>
    <position coordinate="azimuth">10</position><position coordinate="elevation">5</position>
  </audioBlockFormat>
</audioChannelFormat>
</audioFormatExtended>)"sv;
    const auto data = pcm(stereo_words);
    const auto metadata = authored_chna() + chunk("axml", xml);
    auto reader = open(stereo_bw64_header(data.size(), metadata.size()) + data + metadata);
    const auto check_read = [&](unsigned start, unsigned count) {
        const auto scene = reader->read(count);
        CHECK(scene && scene->data().elements.size() == 2 && scene->data().planes.size() == 1);
        const auto samples = std::vector<float>(right.begin() + start, right.begin() + start + count);
        CHECK(scene->plane(SignalId(2))->samples == samples);
        for (unsigned i = 0; i < 2; ++i) {
            const auto& object = std::get<MonoObject>(scene->data().elements[i].content);
            const auto& ramp = std::get<AdmPolarRamp>(object.initial);
            CHECK(object.signal == SignalId(2) && ramp.first.azimuth == (i ? -30 : 30));
            CHECK(ramp.first.elevation == 0 && ramp.last.elevation == 0 && ramp.first.azimuth == ramp.last.azimuth);
        }
#if OOA_TEST_ADM_RENDERER
        auto setup = EarRenderer::create(make_layout(LayoutPreset::surround_5_1), 48000, scene->data().info.epoch);
        CHECK(setup.renderer);
        const auto result = setup.renderer->process(*scene);
        CHECK(result.audio && result.audio->planes.size() == 6);
        for (unsigned c = 0; c < 6; ++c)
            for (unsigned i = 0; i < count; ++i) {
                const auto expected = samples[i] * (c == 0 ? .5f : c == 1 ? 1.f : 0.f);
                CHECK(std::abs(result.audio->planes[c][i] - expected) < 1e-6f);
            }
#endif
    };
    check_read(0, 4);
    reader->seek(1, 2);
    check_read(1, 1);
    check_read(2, 2);
}

void programmes_and_fractional_activity() {
    const auto bytes = stereo_file(authored_chna() + chunk("axml", authored_axml) + chunk("sxml", "opaque"));
    auto reader = open(bytes, {.epoch = 101});
    const auto metadata = reader->metadata();
    CHECK(metadata->selected_programme == "APR_1001" && metadata->declared_programme_frames == 8);
    CHECK(metadata->source_frames == 4 && metadata->readable_frames == 4);
    CHECK(metadata->explicit_version == 2 && metadata->programmes.size() == 2);
    CHECK(metadata->programmes[0].id == "APR_1002" && metadata->programmes[0].name == "Bed");
    CHECK(metadata->programmes[1].start == "01:00:00.00000");
    CHECK(metadata->programmes[1].end == "01:00:00.00008S48000");

    const auto inactive = reader->read(100);
    CHECK(inactive->data().info.sample_count == 2 && reader->position() == 2);
    CHECK(inactive->data().elements.empty() && inactive->data().planes.empty());
    const auto frame = reader->read(100);
    CHECK(frame->data().info.sample_count == 2 && frame->data().info.start_sample == 2);
    CHECK(frame->data().elements.size() == 2 && frame->data().planes.size() == 1);
    CHECK(frame->plane(SignalId(2))->samples == std::vector<float>{.5f, .25f});
    CHECK(metadata->elements.size() == 2);
    for (std::size_t i = 0; i < 2; ++i) {
        const auto& metadata_element = metadata->elements[i];
        CHECK(metadata_element.element == frame->data().elements[i].id);
        CHECK(metadata_element.object_path.size() == 1 && metadata_element.object_path[0].occurrence == i);
        CHECK(metadata_element.content && metadata_element.content->id == "ACO_1001");
        CHECK(metadata_element.signal == SignalId(2) && metadata_element.physical_track == 2);
        CHECK(metadata_element.pack_path == std::vector<std::string>{"AP_00031001"});
        CHECK(metadata_element.chna_row == 0);
    }
    const auto ramp_of = [](const SceneFrame& f) -> const AdmPolarRamp& {
        return std::get<AdmPolarRamp>(std::get<MonoObject>(f.data().elements[0].content).initial);
    };
    const auto& ramp = ramp_of(*frame);
    CHECK(ramp.begin_sample == 2 && ramp.end_sample == 4);
    CHECK(ramp.begin_fraction.numerator == 3 && ramp.begin_fraction.denominator == 4);
    CHECK(ramp.end_fraction.numerator == 1 && ramp.end_fraction.denominator == 4);
    CHECK(ramp.first.azimuth == 30 && ramp.last.azimuth == -30);
    CHECK(std::abs(gain_ramp_fraction(ramp, 2) - .3) < 1e-12);
    CHECK(!reader->read(1));
    reader->seek(3, 102);
    const auto suffix = reader->read(1);
    CHECK(suffix->data().info.epoch == 102 && suffix->plane(SignalId(2))->samples == std::vector<float>{.25f});
    CHECK(ramp_of(*suffix).begin_sample == 2 && std::abs(gain_ramp_fraction(ramp_of(*suffix), 3) - .7) < 1e-12);
    const auto axml = metadata->axml;
    reader.reset();
    CHECK(axml && *axml == authored_axml);

#if OOA_TEST_ADM_RENDERER
    auto renderer = EarRenderer::create(make_layout(LayoutPreset::stereo), 48000, 101);
    CHECK(renderer.renderer);
    const auto gap = renderer.renderer->process(*inactive);
    CHECK(gap.audio && gap.audio->planes == std::vector(2, std::vector(2, 0.0f)));
    const auto rendered = renderer.renderer->process(*frame);
    CHECK(rendered.audio && rendered.audio->planes.size() == 2);
    CHECK(std::abs(rendered.audio->planes[0][0] - .7f) < 1e-6f);
    CHECK(std::abs(rendered.audio->planes[1][1] - .35f) < 1e-6f);
#endif

    reader = open(bytes, {.programme_id = "APR_1002"});
    const auto bed_metadata = reader->metadata();
    const auto bed = reader->read(99);
    CHECK(bed_metadata->readable_frames == 2 && bed_metadata->declared_programme_frames == 2);
    CHECK(bed->data().info.sample_count == 2 && bed->data().planes.size() == 2 && !reader->read(1));
    CHECK(bed_metadata->elements[0].chna_row == 2 && bed_metadata->elements[0].slot == 0);
    const auto& silent = bed_metadata->elements[1];
    CHECK(silent.slot == 1 && !silent.uid && !silent.physical_track && !silent.chna_row);
    CHECK(bed->plane(silent.signal)->samples == std::vector<float>{0.0f, 0.0f});
    CHECK(bed->plane(SignalId(1))->samples == std::vector<float>{.25f, .125f});
    rejects(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { reader->seek(3, 42); });
    CHECK(reader->position() == 2);
    rejects(AdmErrorKind::missing_programme, AdmStage::binding,
            [&] { open(bytes, {.programme_id = "APR_10AA"}); });
}

void input_diagnostics_and_limits() {
    const auto valid = stereo_file(stereo_chna());
    rejects(AdmErrorKind::invalid_argument, AdmStage::container,
            [] { (void)AdmReader::open(std::unique_ptr<std::istream>{}); });
    rejects(AdmErrorKind::unsupported, AdmStage::container, [] { open(stereo_file("")); });
    rejects(AdmErrorKind::unsupported, AdmStage::container, [] { open(stereo_file(chna(0, 0))); });
    rejects(AdmErrorKind::unsupported, AdmStage::container, [] { open(stereo_file(chunk("bxml", "opaque"))); });
    rejects(AdmErrorKind::invalid_data, AdmStage::container,
            [] { open(stereo_file(stereo_chna() + chunk("sxml", "opaque"))); });
    rejects(AdmErrorKind::invalid_data, AdmStage::xml, [] { open(stereo_file(chunk("axml", ""))); });
    rejects(AdmErrorKind::unsupported, AdmStage::xml,
            [] { open(stereo_file(stereo_chna() + chunk("axml", "<other/>"))); });
    const auto invalid = rejects(AdmErrorKind::invalid_data, AdmStage::xml,
        [] { open(stereo_file(stereo_chna() + chunk("axml", invalid_axml))); });
    CHECK(invalid.xml_line == 2 && invalid.xml_column && invalid.byte_offset);
    const auto empty = open(stereo_file(chna(0, 0) + chunk("axml", "<audioFormatExtended/>")));
    const auto empty_frame = empty->read(8);
    CHECK(empty_frame && empty_frame->data().elements.empty() && empty_frame->data().planes.empty());
    CHECK(empty_frame->data().info.sample_count == 4 && !empty->read(8));
    auto no_pcm = open(stereo_file(stereo_chna(), {}));
    CHECK(no_pcm->metadata()->source_frames == 0 && !no_pcm->read(1));
    no_pcm->seek(0, 5);
    CHECK(no_pcm->position() == 0 && !no_pcm->read(1));

    AdmReaderOptions options;
    options.limits.max_pcm_bytes_per_read = 35; // 4 encoded + 8 interleaved + 24 planar bytes per frame.
    rejects(AdmErrorKind::resource_limit, AdmStage::reader, [&] { open(valid, options); });
    options.limits.max_pcm_bytes_per_read = 0;
    rejects(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { open(valid, options); });
    options.limits.max_pcm_bytes_per_read = 71;
    const auto one_frame = open(valid, options);
    rejects(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { (void)one_frame->read(0); });
    CHECK(one_frame->position() == 0);
    for (std::size_t i = 0; i < 4; ++i) {
        const auto frame = one_frame->read(std::numeric_limits<std::uint32_t>::max());
        CHECK(frame->data().info.sample_count == 1 && one_frame->position() == i + 1);
        CHECK(frame->plane(SignalId(1))->samples == std::vector<float>{left[i]});
    }
    CHECK(!one_frame->read(1));
    options = {};
    options.limits.max_chna_slots = 1;
    const auto limit = rejects(AdmErrorKind::resource_limit, AdmStage::container, [&] { open(valid, options); });
    CHECK(limit.byte_offset == 60);
    options = {};
    options.limits.max_frame_metadata_bytes = 1;
    auto small_metadata = open(valid, options);
    rejects(AdmErrorKind::resource_limit, AdmStage::timeline, [&] { (void)small_metadata->read(1); });
    CHECK(small_metadata->position() == 0);
}

class ControlledBuffer final : public std::stringbuf {
public:
    explicit ControlledBuffer(std::string bytes) : std::stringbuf(std::move(bytes), std::ios::in) {}
    bool short_read{};
    bool fail_seek{};
    bool read_allocation_failure{};
    bool seek_allocation_failure{};
    bool allocation_failure_after_read{};

private:
    std::streamsize xsgetn(char* out, std::streamsize requested) override {
        if (std::exchange(read_allocation_failure, false)) {
            // Leave the physical cursor partway through the PCM request.
            (void)std::stringbuf::xsgetn(out, 1);
            throw std::bad_alloc();
        }
        const auto actual = std::stringbuf::xsgetn(out, requested - (short_read && requested > 0 ? 1 : 0));
        if (std::exchange(allocation_failure_after_read, false) && actual == requested) {
            fail_next_allocation = true;
        }
        return actual;
    }
    pos_type seekoff(off_type offset, std::ios::seekdir direction, std::ios::openmode mode) override {
        if (std::exchange(seek_allocation_failure, false)) {
            (void)std::stringbuf::seekoff(offset, direction, mode);
            throw std::bad_alloc();
        }
        if (fail_seek) return pos_type(off_type(-1));
        return std::stringbuf::seekoff(offset, direction, mode);
    }
};

class ControlledStream final : public std::istream {
public:
    explicit ControlledStream(std::string bytes) : std::istream(nullptr), buffer(std::move(bytes)) {
        rdbuf(&buffer);
    }
    ControlledBuffer buffer;
};

void transactional_reads() {
    auto stream = std::make_unique<ControlledStream>(stereo_file(stereo_chna()));
    auto& buffer = stream->buffer;
    auto reader = AdmReader::open(std::move(stream), {.epoch = 10});
    const auto first = reader->read(1);
    CHECK(reader->position() == 1);
    buffer.short_read = true;
    const auto error = rejects(AdmErrorKind::io, AdmStage::container, [&] { (void)reader->read(2); });
    CHECK(error.byte_offset == 48 && reader->position() == 1);
    buffer.short_read = false;
    rejects(AdmErrorKind::io, AdmStage::container, [&] { (void)reader->read(1); });
    buffer.fail_seek = true;
    rejects(AdmErrorKind::io, AdmStage::container, [&] { reader->seek(0, 90); });
    CHECK(reader->position() == 1);
    buffer.fail_seek = false;
    reader->seek(1, 11);
    rejects(AdmErrorKind::invalid_argument, AdmStage::reader, [&] { reader->seek(5, 91); });
    auto recovered = reader->read(8);
    CHECK(recovered->data().info.epoch == 11 && recovered->data().info.start_sample == 1);
    CHECK(recovered->plane(SignalId(2))->samples == std::vector<float>{-.25f, .5f, .25f});
    CHECK(reader->position() == 4 && !reader->read(1));
    CHECK(first->data().info.epoch == 10 && first->plane(SignalId(2))->samples == std::vector<float>{-.5f});

    // The lower-level encoded scratch cap can return a positive short read.
    std::vector<std::int16_t> words(160'000, 2048);
    auto long_file = open(stereo_file(stereo_chna(), words), {.limits = {.max_pcm_bytes_per_read = 4 * 1024 * 1024}});
    auto partial = long_file->read(80'000);
    CHECK(partial->data().info.sample_count == 65'536 && long_file->position() == 65'536);
    auto remaining = long_file->read(80'000);
    CHECK(remaining->data().info.start_sample == 65'536 && remaining->data().info.sample_count == 14'464);
    CHECK(remaining->plane(SignalId(1))->samples.back() == .0625f && !long_file->read(1));
}

void stream_allocation_failures() {
    for (const bool seek_failure : {false, true}) {
        auto stream = std::make_unique<ControlledStream>(stereo_file(stereo_chna()));
        auto& buffer = stream->buffer;
        auto reader = AdmReader::open(std::move(stream), {.epoch = 20});
        const auto first = reader->read(1);
        CHECK(first && reader->position() == 1);
        bool allocation_failed = false;
        try {
            if (seek_failure) {
                buffer.seek_allocation_failure = true;
                reader->seek(0, 21);
            } else {
                buffer.read_allocation_failure = true;
                (void)reader->read(2);
            }
        } catch (const std::bad_alloc&) {
            allocation_failed = true;
        }
        CHECK(allocation_failed && reader->position() == 1);

        reader->seek(reader->position(), 22);
        const auto recovered = reader->read(2);
        CHECK(recovered && recovered->data().info.start_sample == 1 && recovered->data().info.epoch == 22);
        CHECK(recovered->plane(SignalId(1))->samples == std::vector<float>{.125f, -.25f});
        CHECK(recovered->plane(SignalId(2))->samples == std::vector<float>{-.25f, .5f});
        CHECK(reader->position() == 3);
        CHECK(first->data().info.epoch == 20 && first->plane(SignalId(1))->samples == std::vector<float>{.25f});
    }
}

void post_pcm_allocation_failure() {
    auto stream = std::make_unique<ControlledStream>(stereo_file(stereo_chna()));
    auto& buffer = stream->buffer;
    const auto reader = AdmReader::open(std::move(stream), {.epoch = 31});
    const auto first = reader->read(1);
    CHECK(first && reader->position() == 1);

    // PCM has reached the reader when the next allocation fails.
    buffer.allocation_failure_after_read = true;
    bool allocation_failed = false;
    try {
        (void)reader->read(2);
    } catch (const std::bad_alloc&) {
        allocation_failed = true;
    }
    CHECK(allocation_failed && !fail_next_allocation && !buffer.allocation_failure_after_read);
    CHECK(reader->position() == 1);

    const auto retried = reader->read(2);
    CHECK(retried && retried->data().info.start_sample == 1 && retried->data().info.epoch == 31);
    CHECK(retried->plane(SignalId(1))->samples == std::vector<float>{.125f, -.25f});
    CHECK(retried->plane(SignalId(2))->samples == std::vector<float>{-.25f, .5f});
    CHECK(reader->position() == 3);
}

void write_file(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream output(path, std::ios::binary);
    output.exceptions(std::ios::failbit | std::ios::badbit);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    output.close();
}

void write_fixtures(const std::filesystem::path& directory) {
    std::filesystem::create_directories(directory);
    const auto frames = pcm(stereo_words);
    const auto valid = stereo_chna();
    const auto invalid = valid + chunk("axml", invalid_axml);
    write_file(directory / "common-stereo.wav", stereo_bw64_header(frames.size(), valid.size()) + frames + valid);
    write_file(directory / "invalid-axml.wav", stereo_bw64_header(frames.size(), invalid.size()) + frames + invalid);
    write_file(directory / "programmes.wav", stereo_file(authored_chna() + chunk("axml", authored_axml)));
}

class TestDirectory {
public:
    TestDirectory() {
        auto base = std::filesystem::temp_directory_path();
        std::random_device random;
        do {
            path = base / ("ooa-adm-reader-" + std::to_string(random()));
        } while (!std::filesystem::create_directory(path));
    }
    ~TestDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    std::filesystem::path path;
};

void sparse_file() {
    constexpr std::uint64_t frames = (std::uint64_t{1} << 32) + 7;
    constexpr auto data_bytes = frames * 4;
    const auto chna_chunk = stereo_chna();
    const auto header = stereo_bw64_header(data_bytes, chna_chunk.size());

    const TestDirectory directory;
    const auto path = directory.path / "sparse.wav";
    {
        std::ofstream file(path, std::ios::binary);
        file.exceptions(std::ios::failbit | std::ios::badbit);
        file.write(header.data(), static_cast<std::streamsize>(header.size()));
        file.seekp(static_cast<std::streamoff>(header.size() + data_bytes - stereo_words.size() * 2));
        const auto end = pcm(stereo_words) + chna_chunk;
        file.write(end.data(), static_cast<std::streamsize>(end.size()));
        file.close();
    }
    const auto reader = AdmReader::open(path);
    CHECK(reader->metadata()->source_frames == frames && reader->metadata()->readable_frames == frames);
    const auto first = reader->read(1);
    CHECK(first->plane(SignalId(1))->samples == std::vector<float>{0.0f});
    reader->seek(frames - 4, 100);
    const auto frame = reader->read(10);
    CHECK(frame->data().info.epoch == 100 && frame->data().info.start_sample == frames - 4);
    CHECK(frame->plane(SignalId(1))->samples == std::vector(left.begin(), left.end()));
    CHECK(frame->plane(SignalId(2))->samples == std::vector(right.begin(), right.end()));
    CHECK(!reader->read(1));
    reader->seek(frames, 101);
    CHECK(reader->position() == frames && !reader->read(1));
    const auto diagnostic = rejects(AdmErrorKind::io, AdmStage::container,
        [&] { (void)AdmReader::open(directory.path / "missing.wav"); });
    CHECK(diagnostic.source == (directory.path / "missing.wav").string());
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc == 3 && std::string_view(argv[1]) == "--write-fixtures") {
            write_fixtures(argv[2]);
        } else if (argc == 2 && std::string_view(argv[1]) == "--sparse") {
            sparse_file();
        } else {
            CHECK(argc == 1);
            common_and_lifetime();
            unassigned_tracks_and_versions();
            shared_position_offsets();
            programmes_and_fractional_activity();
            input_diagnostics_and_limits();
            transactional_reads();
            stream_allocation_failures();
            post_pcm_allocation_failure();
        }
    } catch (const ooa::AdmReaderError& error) {
        std::cerr << error.what() << " (XML line " << error.diagnostic().xml_line.value_or(0) << ")\n";
        return 1;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
