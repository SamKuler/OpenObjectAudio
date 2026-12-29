// SPDX-License-Identifier: Apache-2.0
#include <ooa/adm_reader.hpp>
#include <ooa/adm_serial.hpp>
#include <ooa/adm_writer.hpp>
#include <ooa/renderer.hpp>

#include <cmath>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#ifdef OOA_TEST_COEXISTENCE
void check_coexistence();
#endif

namespace {

void check(bool condition, const char* description) {
    if (!condition)
        throw std::runtime_error(description);
}

const ooa::AdmElementSource& track_source(const ooa::AdmMetadata& metadata, std::uint32_t track) {
    for (const auto& source : metadata.elements) {
        if (source.physical_track == track)
            return source;
    }
    throw std::runtime_error("missing source track");
}

void check_pcm(const ooa::SceneFrame& frame, const ooa::AdmMetadata& metadata,
               std::int64_t start, std::uint64_t epoch, float left, float right) {
    const auto& data = frame.data();
    check(data.info.sample_rate == 48'000 && data.info.start_sample == start &&
          data.info.sample_count == 1 && data.info.epoch == epoch, "incorrect frame clock");
    check(data.elements.size() == 2 && data.planes.size() == 2, "incorrect scene shape");
    const auto* l = frame.plane(track_source(metadata, 1).signal);
    const auto* r = frame.plane(track_source(metadata, 2).signal);
    check(l && r && l != r && l->samples.size() == 1 && r->samples.size() == 1 &&
          l->samples[0] == left && r->samples[0] == right, "incorrect source PCM");
}

void check_render(ooa::EarRenderer& renderer, const ooa::SceneFrame& frame, float left, float right) {
    const auto result = renderer.process(frame);
    check(result.error == ooa::RenderError::none && result.audio.has_value(), "render failed");
    const auto& audio = *result.audio;
    check(audio.layout.size() == 2 && audio.layout[0].role == ooa::SpeakerRole::front_left &&
          audio.layout[1].role == ooa::SpeakerRole::front_right &&
          audio.info.start_sample == frame.data().info.start_sample &&
          audio.info.sample_count == frame.data().info.sample_count &&
          audio.info.epoch == frame.data().info.epoch && audio.planes.size() == 2 &&
          audio.planes[0].size() == 1 && audio.planes[1].size() == 1 &&
          std::abs(audio.planes[0][0] - left) < 1e-6f &&
          std::abs(audio.planes[1][0] - right) < 1e-6f, "incorrect stereo output");
}

void check_reader(const std::filesystem::path& path) {
    ooa::AdmReaderOptions options;
    options.epoch = 7;
    auto reader = ooa::AdmReader::open(path, options);
    const auto metadata = reader->metadata();
    check(metadata && metadata->source_frames == 4 && metadata->readable_frames == 4 &&
          metadata->sample_rate == 48'000 && metadata->channels == 2 &&
          metadata->bits_per_sample == 16 && metadata->elements.size() == 2, "incorrect source metadata");
    auto first = reader->read(1);
    check(first && reader->position() == 1, "incorrect position after reading");
    reader->seek(2, 9);
    auto later = reader->read(1);
    check(later && reader->position() == 3, "incorrect position after seeking");
    reader->seek(metadata->readable_frames, 10);
    check(!reader->read(5) && !reader->read(1) && reader->position() == 4, "incorrect EOF");
    reader.reset();

    const auto& left_source = track_source(*metadata, 1);
    const auto& right_source = track_source(*metadata, 2);
    check(metadata->profile == "adm_direct_polar_v1" && !metadata->axml &&
          left_source.uid && right_source.uid && left_source.element != right_source.element &&
          left_source.channel_id == "AC_00010001" && right_source.channel_id == "AC_00010002",
          "incorrect retained channel binding");
    check_pcm(*first, *metadata, 0, 7, 0.25f, -0.5f);
    check_pcm(*later, *metadata, 2, 9, -0.25f, 0.5f);

    auto layout = ooa::make_layout(ooa::LayoutPreset::stereo);
    check(static_cast<bool>(ooa::validate_layout(layout)), "invalid stereo target");
    auto renderer = ooa::EarRenderer::create(std::move(layout), metadata->sample_rate, 7);
    check(renderer.error == ooa::RenderError::none && renderer.renderer &&
          renderer.renderer->supports_adm_direct_speakers(), "renderer setup failed");
    check_render(*renderer.renderer, *first, 0.25f, -0.5f);
    renderer.renderer->reset(9);
    check_render(*renderer.renderer, *later, -0.25f, 0.5f);

    // Reuse the retained BW64 channels on a non-standard installation.
    const ooa::SpeakerLayout target{{ooa::SpeakerRole::custom, ooa::PolarPosition{-30, 0, 2}, 9},
                                    {ooa::SpeakerRole::custom, ooa::PolarPosition{0, 45, 1}, 4},
                                    {ooa::SpeakerRole::custom, ooa::PolarPosition{30, 0, 3}, 2}};
    auto array = ooa::EarRenderer::create(target, metadata->sample_rate, 9, {.adapt_bed = true});
    check(array.renderer && array.renderer->supports_adm_direct_speakers(), "custom speaker setup failed");
    const auto output = array.renderer->process(*later);
    check(output.audio && output.audio->planes == std::vector<std::vector<float>>{{.5f}, {0}, {-.25f}},
          "incorrect ADM channel directions on a custom installation");
}

void check_xml_error(const std::filesystem::path& path) {
    std::unique_ptr<std::istream> stream = std::make_unique<std::ifstream>(path, std::ios::binary);
    check(static_cast<bool>(*stream), "missing invalid AXML fixture");
    try {
        const auto reader = ooa::AdmReader::open(std::move(stream));
    } catch (const ooa::AdmReaderError& error) {
        const auto& diagnostic = error.diagnostic();
        check(diagnostic.kind == ooa::AdmErrorKind::invalid_data && diagnostic.stage == ooa::AdmStage::xml &&
              diagnostic.xml_line && *diagnostic.xml_line > 0, "incorrect typed XML diagnostic");
        return;
    }
    throw std::runtime_error("accepted invalid AXML");
}

void check_catalogue(const std::filesystem::path& path) {
    ooa::AdmReaderLimits limits;
    limits.max_pcm_bytes_per_read = 1;
    limits.max_binding_work = 1;
    const auto catalogue = ooa::AdmReader::read_catalogue(path, limits);
    check(catalogue.sample_rate == 48'000 && catalogue.channels == 2 &&
          catalogue.bits_per_sample == 16 && catalogue.source_frames == 4, "incorrect catalogue source format");
    check(catalogue.programmes.size() == 2 && catalogue.programmes[0].id == "APR_1002" &&
          catalogue.programmes[1].id == "APR_1001" && catalogue.default_programme == "APR_1001" &&
          catalogue.programmes[1].end == "01:00:00.00008S48000", "incorrect programme catalogue");
}

// Writes a stereo bed through the installed SDK and reads it back.
void check_writer() {
    std::random_device random;
    const auto path = std::filesystem::temp_directory_path() /
                      ("ooa-installed-adm-" + std::to_string(random()) + ".wav");
    ooa::AdmWriterDescription description;
    description.sample_format = ooa::AdmWriterSampleFormat::int16;
    description.items.emplace_back(ooa::AdmWriterBed{"Stereo", "0+2+0"});
    description.programmes.push_back({"Main", {0}});
    const float left[]{0.25f, -0.25f}, right[]{-0.5f, 0.5f};
    const float* planes[]{left, right};
    auto writer = ooa::AdmWriter::create(path, std::move(description));
    writer->write(planes, 2);
    const auto result = writer->finish();
    writer.reset();
    try {
        auto reader = ooa::AdmReader::open(path);
        const auto metadata = reader->metadata();
        check(metadata->readable_frames == 2 && metadata->declared_programme_frames == 2 &&
              metadata->selected_programme == result.programme_ids.at(0), "incorrect written programme");
        const auto& l = track_source(*metadata, 1);
        const auto& r = track_source(*metadata, 2);
        check(l.uid == result.tracks.at(0).uid && r.uid == result.tracks.at(1).uid, "incorrect written tracks");
        const auto frame = reader->read(2);
        check(frame && frame->plane(l.signal)->samples == std::vector<float>{0.25f, -0.25f} &&
              frame->plane(r.signal)->samples == std::vector<float>{-0.5f, 0.5f}, "incorrect written PCM");
    } catch (...) {
        std::filesystem::remove(path);
        throw;
    }
    std::filesystem::remove(path);
}

std::string serial_frame(unsigned counter, const char* start, const char* type, const char* afe) {
    return std::string("<frame version=\"ITU-R_BS.2125-1\"><frameHeader><frameFormat frameFormatID=\"FF_0000000") +
           std::to_string(counter) + "\" start=\"" + start + "\" duration=\"00:00:00.00002S48000\" type=\"" + type +
           "\" flowID=\"5d3f2c1e-0b7a-4e6f-9c8d-1a2b3c4d5e6f\"></frameFormat>"
           "<transportTrackFormat transportID=\"TP_0001\" numTracks=\"1\" numIDs=\"1\"><audioTrack trackID=\"2\">"
           "<audioTrackUIDRef>ATU_00000001</audioTrackUIDRef></audioTrack></transportTrackFormat></frameHeader>"
           "<audioFormatExtended version=\"ITU-R_BS.2076-2\">" + afe + "</audioFormatExtended></frame>";
}

// Presents one S-ADM frame of a left object on PCM track 2 and renders it.
void check_serial() {
    const std::string afe =
        "<audioProgramme audioProgrammeID=\"APR_1001\" audioProgrammeName=\"p\" start=\"00:00:01.00000\">"
        "<audioContentIDRef>ACO_1001</audioContentIDRef></audioProgramme>"
        "<audioContent audioContentID=\"ACO_1001\" audioContentName=\"c\">"
        "<audioObjectIDRef>AO_1001</audioObjectIDRef></audioContent>"
        "<audioObject audioObjectID=\"AO_1001\" audioObjectName=\"o\"><audioPackFormatIDRef>AP_00031001"
        "</audioPackFormatIDRef><audioTrackUIDRef>ATU_00000001</audioTrackUIDRef></audioObject>"
        "<audioPackFormat audioPackFormatID=\"AP_00031001\" audioPackFormatName=\"p\" typeLabel=\"0003\" "
        "typeDefinition=\"Objects\"><audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef></audioPackFormat>"
        "<audioChannelFormat audioChannelFormatID=\"AC_00031001\" audioChannelFormatName=\"c\" typeLabel=\"0003\" "
        "typeDefinition=\"Objects\"><audioBlockFormat audioBlockFormatID=\"AB_00031001_00000001\" "
        "rtime=\"00:00:00.00000S48000\" duration=\"00:00:00.00002S48000\"><position coordinate=\"azimuth\">30"
        "</position><position coordinate=\"elevation\">0</position></audioBlockFormat></audioChannelFormat>"
        "<audioTrackUID UID=\"ATU_00000001\"><audioChannelFormatIDRef>AC_00031001</audioChannelFormatIDRef>"
        "<audioPackFormatIDRef>AP_00031001</audioPackFormatIDRef></audioTrackUID>";
    ooa::AdmSerialOptions options;
    options.sample_rate = 48'000;
    options.channels = 2;
    options.epoch = 3;
    auto serial = ooa::AdmSerialReader::create(options);
    const auto waiting = serial->push(serial_frame(1, "00:00:00.47998S48000", "intermediate", ""));
    check(waiting.status == ooa::AdmSerialStatus::waiting && serial->remaining() == 2, "incorrect waiting frame");
    const float silent[4]{};
    const auto empty = serial->read(silent, 2);
    check(empty && empty->data().elements.empty() && !serial->read(silent, 2), "incorrect waiting PCM");
    ooa::AdmSerialReceiverOptions receive_options;
    receive_options.sample_rate = options.sample_rate;
    receive_options.timeout = 2;
    const auto make_receiver = &ooa::AdmSerialReceiver::create;
    auto receiver = make_receiver(receive_options);
    const auto xml = serial_frame(2, "00:00:01.00000", "full", afe.c_str());
    const std::string_view text(xml);
    check(receiver->receive({0, 7, 1, false, true, text.substr(50)}).empty() &&
          receiver->receive({65535, 7, 2, true, false, text.substr(0, 50)}).empty(),
          "premature S-ADM fragment delivery");
    const auto received = receiver->advance(3);
    check(received.size() == 1 && received[0].kind == ooa::AdmSerialDeliveryKind::document &&
          received[0].pcm_start == 7 && received[0].pcm_count == 2 && receiver->finish().empty(),
          "incorrect S-ADM fragment assembly or media time");
    const auto first = serial->push(received[0].document);
    check(first.status == ooa::AdmSerialStatus::resynchronised && first.header.start_sample == 0 &&
          first.header.sample_count == 2 && first.epoch == 4, "incorrect S-ADM frame header");
    const float interleaved[4]{-0.5f, 0.25f, 0.5f, -0.25f};
    const auto frame = serial->read(interleaved, 2);
    const auto metadata = serial->metadata();
    check(frame && metadata && metadata->elements.size() == 1 && frame->data().info.start_sample == 0 &&
          frame->data().info.epoch == 4 && frame->plane(metadata->elements[0].signal) &&
          frame->plane(metadata->elements[0].signal)->samples == std::vector<float>{0.25f, -0.25f},
          "incorrect S-ADM PCM");
    auto renderer = ooa::EarRenderer::create(ooa::make_layout(ooa::LayoutPreset::stereo), 48'000, 4);
    check(renderer.error == ooa::RenderError::none && renderer.renderer, "renderer setup failed");
    const auto result = renderer.renderer->process(*frame);
    check(result.error == ooa::RenderError::none && result.audio &&
          std::abs(result.audio->planes[0][0] - 0.25f) < 1e-6f && std::abs(result.audio->planes[1][0]) < 1e-6f,
          "incorrect S-ADM rendering");
    // The next frame as two divided chunks: the static elements with the
    // transport, then the channel format with its next block.
    const auto replaced = [](std::string text, std::string_view from, std::string_view to) {
        return text.replace(text.find(from), from.size(), to);
    };
    const auto channel_at = afe.find("<audioChannelFormat ");
    const auto channel_end = afe.find("</audioChannelFormat>") + 21;
    const auto channel = replaced(
        replaced(afe.substr(channel_at, channel_end - channel_at), "_00000001\"", "_00000002\""),
        "rtime=\"00:00:00.00000S48000\"", "rtime=\"00:00:00.00002S48000\"");
    const auto chunk = [&](const std::string& elements, unsigned index) {
        auto text = replaced(serial_frame(3, "00:00:01.00002S48000", "divided", elements.c_str()), "FF_00000003",
                         "FF_00000003_0" + std::to_string(index));
        text = replaced(text, "type=\"divided\"", "type=\"divided\" numMetadataChunks=\"2\"");
        if (index == 2) {
            const auto at = text.find("<transportTrackFormat");
            text.erase(at, text.find("</frameHeader>") - at);
        }
        return text;
    };
    const auto statics = afe.substr(0, channel_at) + afe.substr(channel_end);
    // A 90 kHz transport tick of 90000 coincides with the first PCM
    // sample delivered above. Four ticks later the next two samples start.
    auto timed = ooa::AdmSerialReceiver::create_with_clock(
        receive_options, {90'000, 90'000, received[0].pcm_start});
    timed->resume_recording(*receiver);
    receiver.reset();
    check(timed->receive({1, 90'004, 0, true, true, chunk(statics, 1)}).empty() &&
          timed->receive({2, 90'004, 1, true, true, chunk(channel, 2)}).empty(), "premature divided frame");
    const auto parts = timed->finish();
    check(parts.size() == 2 && parts[0].pcm_start == 9 && parts[0].pcm_count == 0 &&
          parts[1].pcm_start == 9 && parts[1].pcm_count == 2 && parts[1].pcm_skip == 0 && !parts[0].realigned,
          "incorrect recording position after the clock restart");
    // A minute of measured ticks at -50 ppm. After an hour the nominal
    // clock would place the same frame 8640 samples early.
    auto measured = ooa::AdmSerialReceiver::create_with_clock_span(
        receive_options, {90'000, 7}, {5'489'730, 2'880'007});
    check(measured->receive({1, 90'004 + 60 * 5'399'730, 0, true, true, xml}).empty(), "premature full frame");
    const auto hour = measured->finish();
    check(hour.size() == 1 && hour[0].pcm_start == 172'800'009 && hour[0].pcm_count == 2,
          "incorrect measured media clock");
    // Two minutes average exactly 90 kHz. The second minute runs at +50 ppm.
    const ooa::AdmSerialClockPoint observations[]{{90'000, 7}, {5'489'730, 2'880'007}, {10'890'000, 5'760'007}};
    auto varying = ooa::AdmSerialReceiver::create_with_clock_points(receive_options, observations);
    check(varying->receive({1, 8'189'865, 0, true, true, xml}).empty(), "premature calibrated frame");
    const auto middle = varying->finish();
    check(middle.size() == 1 && middle[0].pcm_start == 4'320'007 && middle[0].document == xml,
          "incorrect time at 90 seconds of varying media clock");
    // A 16-bit media timestamp wraps 82 times in the first minute.
    receive_options.timestamp_bits = 16;
    auto sparse = ooa::AdmSerialReceiver::create_with_clock_points(receive_options, observations);
    sparse->set_frame_clock_tolerance(0);
    const auto minute_afe = replaced(afe, "rtime=\"00:00:00.00000S48000\"", "rtime=\"00:01:00.00000S48000\"");
    const auto minute = serial_frame(4, "00:01:01.00000", "full", minute_afe.c_str());
    check(sparse->receive({1, 90'000, 0, true, true, xml}).empty() &&
          sparse->receive({3, 5'489'730, 1, true, true, minute}).empty(), "premature S-ADM recovery");
    const auto recovered = sparse->finish();
    check(recovered.size() == 3 && recovered[1].kind == ooa::AdmSerialDeliveryKind::lost &&
          recovered[2].document == minute && recovered[2].timestamp == 5'489'730 &&
          recovered[2].pcm_start == 2'880'007 && recovered[2].pcm_skip == 2'879'998,
          "incorrect S-ADM recovery across media timestamp wraps");
    // Join at the minute marker using only the recorded 16-bit readings.
    const ooa::AdmSerialClockReading readings[]{{50'242, 2'880'007}, {11'024, 5'760'007}};
    auto joined = ooa::AdmSerialReceiver::create_with_clock_readings(
        receive_options, {90'000, 90'000, 7}, readings, 270);
    joined->set_frame_clock_anchor(48'000, 7, 0);
    check(joined->receive({3, 50'242, 0, true, true, minute}).empty(), "premature S-ADM entry");
    const auto entry = joined->finish();
    check(entry.size() == 1 && entry[0].document == minute && entry[0].timestamp == recovered[2].timestamp &&
          entry[0].pcm_start == recovered[2].pcm_start && entry[0].pcm_count == 2 && !entry[0].pcm_skip,
          "incorrect initial S-ADM cycle");
    // Independent clock logs around the same cue. The frame starts 1/3 ms
    // into the media log, between PCM observations at -1 and 50 ms.
    const ooa::AdmSerialClockObservation media[]{{0, 90'000}, {100, 99'000}};
    const ooa::AdmSerialClockObservation samples[]{{-1, 2'879'943}, {50, 2'882'391}};
    auto logged = ooa::AdmSerialReceiver::create_with_clock_traces(receive_options, media, samples);
    check(logged->receive({3, 90'030, 0, true, true, minute}).empty(), "premature S-ADM delivery");
    const auto cue = logged->finish();
    check(cue.size() == 1 && cue[0].document == minute && cue[0].timestamp == 90'030 &&
          cue[0].pcm_start == entry[0].pcm_start && cue[0].pcm_count == 2, "incorrect asynchronous cue");
    const auto part = serial->push(parts[0].document);
    check(part.status == ooa::AdmSerialStatus::partial && serial->remaining() == 0 && part.header.chunk == 1u,
          "incorrect divided S-ADM chunk");
    const auto last = serial->push(parts[1].document);
    check(last.status == ooa::AdmSerialStatus::presented && last.header.start_sample == 2 &&
          last.header.sample_count == 2 && last.epoch == 4, "incorrect divided S-ADM frame");
    const auto next = serial->read(interleaved, 2);
    check(next && next->data().info.start_sample == 2 && serial->metadata()->elements.size() == 1 &&
          next->plane(serial->metadata()->elements[0].signal)->samples == std::vector<float>{0.25f, -0.25f},
          "incorrect divided S-ADM PCM");

    serial->reset();
    const auto restart = serial->push(cue[0].document);
    check(restart.status == ooa::AdmSerialStatus::resynchronised && restart.epoch == 5 &&
          restart.header.start_sample == 2'880'000, "incorrect programme time after rejoining");
    // A window of the recording from sample 2,880,006. Track 2 has an impulse at the cue.
    const float window[]{0.0f, 0.0f, 0.25f, -1.0f, 0.5f, 0.0f};
    const auto resumed = serial->read(window + 2 * (cue[0].pcm_start - 2'880'006), cue[0].pcm_count);
    const auto* pulse = resumed ? resumed->plane(serial->metadata()->elements.at(0).signal) : nullptr;
    check(pulse && pulse->samples == std::vector<float>{-1.0f, 0.0f}, "incorrect PCM after clock calibration");

    // Queue both intervals. The divided frame can arrive before the first
    // output, but cannot seal the stream until its last chunk is present.
    options.matrix_fir = true;
    auto buffered = ooa::AdmSerialReader::create(options);
    const auto opening = buffered->push(serial_frame(2, "00:00:01.00000", "full", afe.c_str()));
    check(buffered->buffered() && buffered->write(interleaved, 2) == 2, "buffered input failed");
    const auto initial = buffered->metadata();
    check(buffered->push(chunk(statics, 1)).status == ooa::AdmSerialStatus::partial,
          "buffered static chunk was not retained");
    try {
        buffered->finish();
        throw std::runtime_error("accepted an incomplete divided frame");
    } catch (const ooa::AdmReaderError& error) {
        check(error.diagnostic().kind == ooa::AdmErrorKind::invalid_argument && !buffered->finished(),
              "incorrect partial frame diagnostic");
    }
    check(buffered->push(chunk(channel, 2)).header.start_sample == 2 &&
          buffered->write(interleaved, 2) == 2 && !buffered->pull(4).frame, "incorrect lookahead");
    const auto second = buffered->metadata();
    buffered->finish();
    check(buffered->finished() && buffered->pull(2).metadata == initial, "missing initial snapshot");
    for (unsigned i = 0; i < 4; ++i) {
        const auto [scene, snapshot] = buffered->pull(1);
        check(scene && snapshot == (i < 2 ? initial : second) &&
              scene->data().info.start_sample == i && scene->data().info.epoch == opening.epoch &&
              scene->plane(snapshot->elements[0].signal)->samples == std::vector<float>{interleaved[1 + 2*(i%2)]},
              "incorrect buffered S-ADM preview or clock");
        buffered->commit_pull();
    }
    check(!buffered->pull(1).frame, "buffered S-ADM output longer than input");

    try {
        (void)serial->push("<frame");
    } catch (const ooa::AdmReaderError& error) {
        check(error.diagnostic().stage == ooa::AdmStage::xml, "incorrect S-ADM diagnostic");
        return;
    }
    throw std::runtime_error("accepted malformed S-ADM frame");
}

} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2, "expected the path to the ADM fixture directory");
        const std::filesystem::path fixtures{argv[1]};
#ifdef OOA_TEST_COEXISTENCE
        check_coexistence();
#endif
        check_reader(fixtures / "common-stereo.wav");
        check_xml_error(fixtures / "invalid-axml.wav");
        check_catalogue(fixtures / "programmes.wav");
        check_writer();
        check_serial();
#ifdef OOA_TEST_COEXISTENCE
        check_coexistence();
#endif
        std::cout << "ADM SDK catalogue, read, seek, retained frames, stereo rendering, writing and S-ADM frames verified\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
