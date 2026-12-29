// SPDX-License-Identifier: Apache-2.0
#include "fixtures/allocation_overloads.hpp"
#include <ooa/ooa.h>
#include "fixtures/adm_serial.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <new>
#include <string>
#include <vector>

namespace {
thread_local bool counting{};
thread_local std::size_t allocations{}, fail_at{};

void check(bool success, const char* expression, int line) {
    if (!success) {
        std::fprintf(stderr, "line %d: %s (allocation %zu)\n", line, expression, fail_at);
        std::abort();
    }
}
#define CHECK(c) check((c), #c, __LINE__)
} // namespace

// Link ooa_c statically so the exception originates inside the reader or frame views.
void* operator new(std::size_t size) {
    if (counting && ++allocations == fail_at) throw std::bad_alloc();
    if (auto* allocation = std::malloc(size ? size : 1)) return allocation;
    throw std::bad_alloc();
}

namespace {
using Bytes = std::vector<uint8_t>;

Bytes load(const char* path) {
    std::ifstream file(path, std::ios::binary);
    CHECK(file.is_open());
    Bytes bytes{std::istreambuf_iterator<char>(file), {}};
    CHECK(!file.bad() && !bytes.empty());
    return bytes;
}

ooa_status OOA_CALL read_at(void* context, uint64_t offset, uint8_t* output, uint64_t size) {
    const auto& bytes = *static_cast<const Bytes*>(context);
    if (offset > bytes.size() || size > bytes.size() - offset) return OOA_IO_ERROR;
    std::memcpy(output, bytes.data() + offset, static_cast<std::size_t>(size));
    return OOA_OK;
}

template<class Operation>
ooa_status measure(std::size_t failure, Operation operation) {
    allocations = 0;
    fail_at = failure; // Zero counts the entire successful path.
    counting = true;
    const auto status = operation();
    counting = false;
    return status;
}

uint64_t position(const ooa_api_v1& api, const ooa_adm_reader* reader) {
    uint64_t result{};
    CHECK(api.adm_reader_position(reader, &result) == OOA_OK);
    return result;
}

void check_metadata(const ooa_api_v1& api, const ooa_adm_metadata* metadata) {
    ooa_adm_metadata_view info{sizeof(info)};
    CHECK(api.adm_metadata_info(metadata, &info) == OOA_OK);
    CHECK(info.readable_frames == 4 && info.element_count == 2);
    ooa_adm_binding_view left{sizeof(left)};
    CHECK(api.adm_binding(metadata, 0, &left) == OOA_OK);
    CHECK(left.physical_track_known && left.physical_track == 1 && left.signal_id == 1);
}

void check_retry(const ooa_api_v1& api, ooa_adm_reader* reader) {
    ooa_frame* frame{};
    CHECK(api.adm_reader_read(reader, 1, &frame, nullptr) == OOA_OK && frame);
    ooa_frame_info info{sizeof(info)};
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.epoch == 91 && info.start_sample == 1);
    CHECK(info.sample_count == 1 && info.signal_count == 2 && position(api, reader) == 2);
    for (uint32_t i = 0; i < info.signal_count; ++i) {
        ooa_signal_view signal{sizeof(signal)};
        CHECK(api.frame_signal(frame, i, &signal) == OOA_OK && signal.sample_count == 1);
        CHECK(signal.signal_id == i + 1 && signal.samples[0] == (i == 0 ? .125f : -.25f));
    }
    api.frame_release(frame);
}

enum class History { none, input, cascade, quadrature };

// The centre on track 2 travels either through a two-sample delay or
// through a timed encoder and a decoder with one sample of delay each.
std::string matrix_frame(History history, bool second) {
    const bool cascade = history == History::cascade;
    if (second && !cascade) return SADM_FRAME("2", "00004", "intermediate") "/></frameHeader></frame>";
    std::string xml = second ? SADM_FRAME("2", "00004", "full") : SADM_FRAME("1", "00000", "full");
    xml += "/>"
        "<transportTrackFormat transportID='TP_0001'><audioTrack trackID='1'/></transportTrackFormat>"
        SADM_TRANSPORT("TP_0002", "2") SADM_METADATA SADM_PROGRAMME("delay")
        "<audioContent audioContentID='ACO_1001' audioContentName='c'>"
        "<audioObjectIDRef>AO_1001</audioObjectIDRef></audioContent>"
        "<audioObject audioObjectID='AO_1001' audioObjectName='o'>"
        "<audioPackFormatIDRef>AP_00021001</audioPackFormatIDRef>"
        "<audioTrackUIDRef>ATU_00000001</audioTrackUIDRef></audioObject>"
        "<audioTrackUID UID='ATU_00000001'><audioChannelFormatIDRef>AC_00010003</audioChannelFormatIDRef>";
    xml += cascade ? "<audioPackFormatIDRef>AP_00021002</audioPackFormatIDRef>"
                   : "<audioPackFormatIDRef>AP_00021001</audioPackFormatIDRef>";
    xml += "</audioTrackUID>"
        "<audioPackFormat audioPackFormatID='AP_00021001' audioPackFormatName='p' typeLabel='0002'>";
    xml += cascade ? "<encodePackFormatIDRef>AP_00021002</encodePackFormatIDRef>"
                   : "<inputPackFormatIDRef>AP_00010001</inputPackFormatIDRef>";
    xml += "<outputPackFormatIDRef>AP_00010001</outputPackFormatIDRef>"
        "<audioChannelFormatIDRef>AC_00021001</audioChannelFormatIDRef></audioPackFormat>"
        "<audioChannelFormat audioChannelFormatID='AC_00021001' audioChannelFormatName='c' typeLabel='0002'>"
        "<audioBlockFormat audioBlockFormatID='AB_00021001_00000001'>"
        "<outputChannelFormatIDRef>AC_00010003</outputChannelFormatIDRef>";
    if (!cascade) {
        xml += "<matrix><coefficient delay='0.05'";
        if (history == History::quadrature) xml += " phase='90'";
        return xml + ">AC_00010003</coefficient></matrix>"
                     "</audioBlockFormat></audioChannelFormat>" SADM_END_FRAME;
    }
    xml += "<matrix><coefficient delay='0.025'>AC_00021002</coefficient></matrix>"
        "</audioBlockFormat></audioChannelFormat>"
        "<audioPackFormat audioPackFormatID='AP_00021002' audioPackFormatName='encoder' typeLabel='0002'>"
        "<inputPackFormatIDRef>AP_00010001</inputPackFormatIDRef>"
        "<audioChannelFormatIDRef>AC_00021002</audioChannelFormatIDRef></audioPackFormat>"
        "<audioChannelFormat audioChannelFormatID='AC_00021002' audioChannelFormatName='bus' typeLabel='0002'>"
        "<audioBlockFormat duration='" SADM_DURATION "' ";
    xml += second ? "audioBlockFormatID='AB_00021002_00000002' rtime='" SADM_DURATION "'><jumpPosition>1</jumpPosition>"
                  : "audioBlockFormatID='AB_00021002_00000001' rtime='00:00:00.00000'><gain>0.5</gain>";
    return xml + "<matrix><coefficient delay='0.025'>AC_00010003</coefficient></matrix>"
                 "</audioBlockFormat></audioChannelFormat>" SADM_END_FRAME;
}

void serial_retry(const ooa_api_v1& api, bool multi, History history) {
    static constexpr char multi_frame[] =
        SADM_FRAME("1", "00000", "full") "timeReference='local'/>"
        "<transportTrackFormat transportID='TP_0001'><audioTrack trackID='1'/></transportTrackFormat>"
        SADM_TRANSPORT("TP_0002", "2") SADM_METADATA SADM_STATIC_ELEMENTS SADM_CHANNEL("1", "30") SADM_END_FRAME;
    const bool delayed = history != History::none;
    const bool cascade = history == History::cascade;
    const std::string first = delayed ? matrix_frame(history, false) : (multi ? multi_frame : adm_serial_full);
    const std::string second = delayed ? matrix_frame(history, true) : "";
    const ooa_adm_transport_layout layout[] = {{"TP_0001", 1}, {"TP_0002", 2}};
    ooa_adm_serial_config config{sizeof(config), 0, 48000, 2, "APR_1001", "TP_0002"};
    if (multi) {
        config.required_flags = OOA_ADM_MULTI_TRANSPORT;
        config.channels = 0;
        config.transport_id = nullptr;
        config.transports = layout;
        config.transport_count = 2;
    }
    ooa_adm_serial_reader* reader{};
    CHECK(api.adm_serial_create(&config, &reader, nullptr) == OOA_OK);
    ooa_adm_serial_view view{sizeof(view)};
    ooa_adm_diagnostic diagnostic{sizeof(diagnostic)};
    ooa_frame* frame{};
    const float pcm[] = {0, .25f, 0, -.5f, 0, .75f, 0, -1, 0, .125f, 0, -.375f, 0, .625f, 0, -.875f};
    const float rejected[8]{};
    const float spare[] = {.125f, .125f, .125f, .125f};
    const auto deliver = [&](const float* input, uint32_t start, uint32_t count) {
        if (!multi) return api.adm_serial_read(reader, input + 2 * start, count, &frame, &diagnostic);
        const ooa_adm_transport_pcm blocks[] = {
            {"TP_0002", input + 2 * start, view.start_sample + start, view.epoch, 48000, 2, count},
            {"TP_0001", spare + start, view.start_sample + start, view.epoch, 48000, 1, count},
        };
        return api.adm_serial_read_multi(reader, blocks, 2, count, &frame, &diagnostic);
    };
    // The multi-input retry starts after one delivered sample. Rolling back
    // the whole interval would put both caller blocks on the wrong clock.
    const uint32_t start = multi ? 1 : 0;
    const auto push = [&](const std::string& xml, int64_t position) {
        CHECK(api.adm_serial_push(reader, reinterpret_cast<const uint8_t*>(xml.data()), xml.size(),
                                  &view, nullptr) == OOA_OK);
        CHECK(view.start_sample == position && view.sample_count == 4);
    };
    const auto prepare = [&] {
        push(first, 0);
        if (delayed) {
            CHECK(deliver(pcm, 0, 4) == OOA_OK && frame);
            api.frame_release(frame);
            push(second, 4);
        }
        if (start) {
            CHECK(deliver(pcm + 2 * view.start_sample, 0, start) == OOA_OK && frame);
            api.frame_release(frame);
        }
    };
    const auto read = [&] { return deliver(rejected, start, 4 - start); };
    prepare();
    CHECK(measure(0, read) == OOA_OK && frame);
    const auto total = allocations;
    api.frame_release(frame);
    CHECK(total);
    for (std::size_t n = 1; n <= total; ++n) {
        CHECK(api.adm_serial_reset(reader) == OOA_OK);
        prepare();
        CHECK(measure(n, read) == OOA_OUT_OF_MEMORY && !frame);
        CHECK(diagnostic.status == OOA_OUT_OF_MEMORY);
        uint32_t remaining{};
        CHECK(api.adm_serial_remaining(reader, &remaining) == OOA_OK && remaining == 4 - start);
        // Retry sample by sample with different PCM. A failed C view must
        // preserve the prior input history and leave no rejected samples in it.
        for (uint32_t i = start; i < 4; ++i) {
            CHECK(deliver(pcm + 2 * view.start_sample, i, 1) == OOA_OK && frame);
            ooa_frame_info info{sizeof(info)};
            CHECK(api.frame_info(frame, &info) == OOA_OK && info.epoch == view.epoch &&
                  info.start_sample == view.start_sample + i);
            const auto source = info.start_sample - (delayed ? 2 : 0);
            // Output 4 uses the previous frame's bus sample 3 at half gain.
            // Output 5 uses bus 4 at unity with the previous frame's input 3.
            const auto gain = cascade && i == 0 ? .5f : 1.f;
            ooa_signal_view signal{sizeof(signal)};
            CHECK(api.frame_signal(frame, 0, &signal) == OOA_OK && signal.sample_count == 1 &&
                  signal.samples[0] == gain * pcm[2 * source + 1]);
            CHECK(api.adm_serial_remaining(reader, &remaining) == OOA_OK && remaining == 3 - i);
            api.frame_release(frame);
        }
    }
    api.adm_serial_destroy(reader);
    std::printf("verified %zu %sserial read allocation failures%s\n", total, multi ? "multi-input " : "",
                cascade ? " with input and bus history" : delayed ? " with matrix history" : "");
}

void buffered_retry(const ooa_api_v1& api) {
    const std::string xml[] = {matrix_frame(History::quadrature, false), matrix_frame(History::quadrature, true)};
    const float pcm[16] = {0, 0, 0, 0, 0, 0, 0, .25f};
    ooa_adm_serial_config config{sizeof(config), OOA_ADM_SERIAL_FIR, 48000, 2, "APR_1001", "TP_0002"};
    ooa_adm_serial_reader* reader{};
    CHECK(api.adm_serial_create(&config, &reader, nullptr) == OOA_OK);
    ooa_adm_serial_view view{sizeof(view)};
    ooa_adm_diagnostic diagnostic{sizeof(diagnostic)};
    ooa_frame* frame{};
    ooa_adm_metadata* metadata{};
    const auto prepare = [&] {
        for (int i = 0; i < 2; ++i) {
            CHECK(api.adm_serial_push(reader, reinterpret_cast<const uint8_t*>(xml[i].data()), xml[i].size(),
                                      &view, nullptr) == OOA_OK);
            uint32_t used{};
            CHECK(api.adm_serial_write(reader, pcm + 8 * i, 4, &used, nullptr) == OOA_OK && used == 4);
        }
        CHECK(api.adm_serial_finish(reader, nullptr) == OOA_OK);
        CHECK(api.adm_serial_pull(reader, 4, &frame, nullptr, nullptr) == OOA_OK);
        api.frame_release(frame);
    };
    const auto pull = [&] { return api.adm_serial_pull(reader, 4, &frame, &metadata, &diagnostic); };
    prepare();
    CHECK(measure(0, pull) == OOA_OK && frame && metadata);
    const auto total = allocations;
    CHECK(total);
    api.frame_release(frame);
    api.adm_metadata_release(metadata);

    // Input 3 arrives two samples late. At output 4 and 6 the signed
    // quarter-turn impulse is ±0.25 * 2 * Blackman(1) / pi (radius 3600).
    const float expected[] = {.15915489f, 0, -.15915489f, 0};
    for (std::size_t n = 1; n <= total; ++n) {
        CHECK(api.adm_serial_reset(reader) == OOA_OK);
        prepare();
        CHECK(measure(n, pull) == OOA_OUT_OF_MEMORY && !frame && !metadata);
        CHECK(diagnostic.status == OOA_OUT_OF_MEMORY);
        // Failure even in the final snapshot allocation must leave the
        // output cursor and the preceding interval's filter history intact.
        for (int i = 0; i < 4; ++i) {
            CHECK(api.adm_serial_pull(reader, 1, &frame, &metadata, &diagnostic) == OOA_OK && frame && metadata);
            ooa_frame_info info{sizeof(info)};
            CHECK(api.frame_info(frame, &info) == OOA_OK && info.epoch == view.epoch &&
                  info.start_sample == 4 + i && info.sample_count == 1);
            ooa_adm_matrix_term_view term{sizeof(term)};
            CHECK(api.adm_matrix_term(metadata, 0, 0, &term) == OOA_OK &&
                  term.phase_degrees == 90. && term.delay_samples == 2);
            ooa_signal_view signal{sizeof(signal)};
            CHECK(api.frame_signal(frame, 0, &signal) == OOA_OK && signal.sample_count == 1 &&
                  std::abs(signal.samples[0] - expected[i]) < 1e-7f);
            api.frame_release(frame);
            api.adm_metadata_release(metadata);
        }
        CHECK(pull() == OOA_END && !frame && !metadata);
    }
    api.adm_serial_destroy(reader);
    std::printf("verified %zu buffered serial pull allocation failures with FIR history\n", total);
}

void sxml_retry(const ooa_api_v1& api, Bytes bytes) {
    ooa_adm_input input{sizeof(input), 0, &bytes, read_at, bytes.size()};
    ooa_adm_reader* reader{};
    CHECK(api.adm_reader_open(&input, nullptr, &reader, nullptr) == OOA_OK);
    const auto document = [&] {
        ooa_adm_metadata* metadata{};
        CHECK(api.adm_reader_metadata(reader, &metadata) == OOA_OK);
        ooa_adm_metadata_view info{sizeof(info)};
        CHECK(api.adm_metadata_info(metadata, &info) == OOA_OK);
        CHECK(info.xml_carrier == OOA_ADM_XML_SXML && info.serial_documents == 3);
        api.adm_metadata_release(metadata);
        return info.serial_document;
    };
    ooa_frame* frame{};
    ooa_adm_diagnostic diagnostic{sizeof(diagnostic)};
    const auto read = [&] { return api.adm_reader_read(reader, 48, &frame, &diagnostic); };
    const auto first_document = [&] {
        // Reading up to sample 48 leaves document 1 visible. Seeking directly
        // to 48 would already select document 2.
        CHECK(api.adm_reader_seek(reader, 0, 91, nullptr) == OOA_OK);
        CHECK(read() == OOA_OK && frame);
        api.frame_release(frame);
        CHECK(position(api, reader) == 48 && document() == 1);
    };
    first_document();
    CHECK(measure(0, read) == OOA_OK && frame);
    const auto last = allocations;
    api.frame_release(frame);
    CHECK(last && position(api, reader) == 96 && document() == 2);

    // Only fail the last C view allocation, after the XML and PCM were read.
    first_document();
    CHECK(measure(last, read) == OOA_OUT_OF_MEMORY && !frame && diagnostic.status == OOA_OUT_OF_MEMORY);
    CHECK(position(api, reader) == 48 && document() == 1);
    CHECK(api.adm_reader_read(reader, 2, &frame, &diagnostic) == OOA_OK && frame);
    CHECK(position(api, reader) == 50 && document() == 2);
    ooa_frame_info info{sizeof(info)};
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.epoch == 91 && info.start_sample == 48);
    CHECK(info.sample_count == 2 && info.signal_count == 1 && info.update_count == 1);
    ooa_update_view motion{sizeof(motion)};
    CHECK(api.frame_update(frame, 0, &motion) == OOA_OK && motion.last.position.x == -30);
    ooa_signal_view signal{sizeof(signal)};
    CHECK(api.frame_signal(frame, 0, &signal) == OOA_OK && signal.sample_count == 2);
    // Track 2 alternates sign with magnitude (sample index + 257) / 512.
    CHECK(signal.samples[0] == 305.f / 512 && signal.samples[signal.sample_stride] == -306.f / 512);
    api.frame_release(frame);
    api.adm_reader_destroy(reader);
    std::printf("verified SXML document transition retry at allocation %zu\n", last);
}
} // namespace

int main(int argc, char** argv) {
    CHECK(argc == 3);
    ooa_api_v1 api{};
    CHECK(ooa_get_api(1, 60, sizeof(api), &api) == OOA_OK);
    for (bool multi : {false, true})
        for (auto history : {History::none, History::input, History::cascade})
            serial_retry(api, multi, history);
    buffered_retry(api);
    sxml_retry(api, load(argv[2]));
    auto bytes = load(argv[1]);
    ooa_adm_input input{sizeof(input), 0, &bytes, read_at, bytes.size()};
    ooa_adm_reader* reader{};
    CHECK(api.adm_reader_open(&input, nullptr, &reader, nullptr) == OOA_OK);

    ooa_adm_metadata* retained{};
    CHECK(api.adm_reader_metadata(reader, &retained) == OOA_OK);
    ooa_adm_metadata* second = retained;
    CHECK(measure(1, [&] { return api.adm_reader_metadata(reader, &second); }) == OOA_OUT_OF_MEMORY);
    CHECK(!second && position(api, reader) == 0);
    check_metadata(api, retained);
    CHECK(api.adm_reader_metadata(reader, &second) == OOA_OK && second);
    api.adm_metadata_release(second);

    // Warm reusable PCM buffers before measuring allocations for each read at sample 1.
    ooa_frame* frame{};
    CHECK(api.adm_reader_read(reader, 4, &frame, nullptr) == OOA_OK && position(api, reader) == 4);
    api.frame_release(frame);
    CHECK(api.adm_reader_seek(reader, 1, 91, nullptr) == OOA_OK);
    ooa_adm_diagnostic diagnostic{sizeof(diagnostic)};
    auto read_three = [&] { return api.adm_reader_read(reader, 3, &frame, &diagnostic); };
    CHECK(measure(0, read_three) == OOA_OK && frame);
    const auto read_allocations = allocations;
    CHECK(read_allocations > 0 && position(api, reader) == 4);
    api.frame_release(frame);

    // The final allocations belong to the C frame views, after the underlying
    // AdmReader has already advanced. Retry at a smaller capacity after each failure.
    for (std::size_t n = 1; n <= read_allocations; ++n) {
        CHECK(api.adm_reader_seek(reader, 1, 91, nullptr) == OOA_OK);
        frame = reinterpret_cast<ooa_frame*>(1);
        CHECK(measure(n, read_three) == OOA_OUT_OF_MEMORY);
        CHECK(!frame && diagnostic.status == OOA_OUT_OF_MEMORY);
        CHECK(position(api, reader) == 1);
        check_retry(api, reader);
    }
    api.adm_reader_destroy(reader);
    check_metadata(api, retained);
    api.adm_metadata_release(retained);
    std::printf("verified %zu read allocation failures and metadata acquisition failure\n", read_allocations);
}
