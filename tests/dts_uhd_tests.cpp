// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_probe.hpp>

#include <initializer_list>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using Bytes = std::vector<std::uint8_t>;
using Status = ooa::DtsProbeStatus;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expression) check((expression), #expression, __LINE__)

// Hand-packed FTOC fields, zero-extended before CRC. The check words were
// computed independently with binascii.crc_hqx(header, 0xffff).
Bytes sync_frame(std::size_t ftoc, std::initializer_list<std::uint8_t> fields,
                 unsigned crc, std::size_t payload = 0) {
    Bytes bytes{0x40, 0x41, 0x1b, 0xf2};
    bytes.insert(bytes.end(), fields);
    bytes.resize(ftoc - 2);
    bytes.push_back(static_cast<std::uint8_t>(crc >> 8));
    bytes.push_back(static_cast<std::uint8_t>(crc));
    bytes.resize(ftoc + payload, 0xa5);
    return bytes;
}

const auto first = sync_frame(11, {0x2a, 0x18, 0x03, 0x20, 0x60}, 0x736e, 15);
// A 36-bit time code precedes the sample rate multiplier.
const auto timed = sync_frame(16, {0x3e, 0x17, 0x0e, 0xca, 0x86, 0x42, 0x00, 0x32, 0x06}, 0x46b3, 15);
const Bytes predictive{0x71, 0xc4, 0x42, 0xe8, 0x14, 0x0b,
                       0x40, 0x41, 0x1b, 0xf2, 0x71, 0xc4, 0x42, 0xe8, 0x01, 0x02, 0x03};

void incremental_frames() {
    ooa::DtsUhdProbe probe;
    CHECK(probe.probe_frame({}, true).status == Status::end);
    CHECK(ooa::probe_dts_uhd_frame(predictive).status == Status::error);
    for (const auto* bytes : {&first, &predictive}) {
        const bool sync = bytes == &first;
        for (std::size_t cut = 0; cut < bytes->size(); ++cut) {
            const auto prefix = std::span(*bytes).first(cut);
            const auto result = probe.probe_frame(prefix);
            CHECK(result.status == Status::need_more && result.consumed_bytes == 0);
            CHECK(result.required_bytes > cut && result.required_bytes <= bytes->size());
            if (cut) {
                auto ending = probe;
                const auto eof = ending.probe_frame(prefix, true);
                CHECK(eof.status == Status::error && eof.consumed_bytes == 0);
            }
        }
        if (sync) CHECK(probe.probe_frame(predictive).status == Status::error);
        auto joined = *bytes;
        joined.insert(joined.end(), predictive.begin(), predictive.end());
        const auto result = probe.probe_frame(joined, true);
        CHECK(result.status == Status::frame_ready && result.consumed_bytes == bytes->size());
        const auto& f = result.frame;
        CHECK(f.frame_bytes == bytes->size() && f.sync_frame == sync);
        CHECK(f.sample_rate == 48000 && f.samples == 1024 && f.audio_chunk_id == 1);
        CHECK(f.ftoc_bytes == (sync ? 11 : 6));
        CHECK(f.metadata_bytes == (sync ? 3 : 0) && f.audio_bytes == (sync ? 12 : 11));
    }
    CHECK(probe.probe_frame(timed).status == Status::error); // Rate change within one stream.
    CHECK(probe.probe_frame(predictive).status == Status::error);
    const auto stamped = probe.probe_frame(timed);
    CHECK(stamped.frame.sample_rate == 44100 && stamped.frame.time_code == 0x876543210ULL);
    const auto next = probe.probe_frame(predictive);
    CHECK(next.frame.sample_rate == 44100 && !next.frame.time_code);
    probe.reset();
    CHECK(probe.probe_frame(predictive).status == Status::error);
    CHECK(probe.probe_frame(first).status == Status::frame_ready);
    CHECK(probe.probe_frame({}, true).status == Status::end);
    CHECK(probe.probe_frame(predictive).status == Status::error);
}

void sync_search() {
    using ooa::find_dts_uhd_sync;
    // Keep only the reported suffix. A second 0x40 interrupts a partial marker.
    Bytes window{0x40, 0x41, 0x40};
    for (std::size_t cut = 1; cut < timed.size(); ++cut) {
        const auto r = find_dts_uhd_sync(window);
        CHECK(r.status == Status::need_more && r.offset == window.size() - cut);
        CHECK(r.required_bytes > cut && r.required_bytes <= timed.size());
        if (cut < 4) CHECK(r.required_bytes == 4);
        if (cut >= 16) CHECK(r.required_bytes == timed.size());
        window.erase(window.begin(), window.begin() + static_cast<std::ptrdiff_t>(r.offset));
        window.push_back(timed[cut]);
    }
    CHECK(find_dts_uhd_sync(window).status == Status::frame_ready);

    // A prediction contains a false sync word. Also skip a bad FTOC CRC
    // and a valid CRC with an unsupported audio chunk ID.
    auto bad = first;
    bad[10] ^= 1;
    const auto unsupported = sync_frame(11, {0x2a, 0x18, 0x03, 0x40, 0x60}, 0x7844, 15);
    Bytes bytes(3, 0xcd);
    for (const auto* part : {&predictive, &unsupported})
        bytes.insert(bytes.end(), part->begin(), part->end());
    bytes.insert(bytes.end(), bad.begin(), bad.end());
    const auto missing = find_dts_uhd_sync(bytes);
    CHECK(missing.status == Status::need_more && missing.offset == bytes.size() && missing.required_bytes == 4);
    const auto end = find_dts_uhd_sync(bytes, true);
    CHECK(end.status == Status::end && end.offset == bytes.size() && !end.required_bytes);
    CHECK(!end.frame_bytes && !end.ftoc_bytes && !end.full_channel && !end.sample_rate && !end.samples);
    const auto at = bytes.size();
    bytes.insert(bytes.end(), timed.begin(), timed.end());
    for (unsigned skip = 0; skip < 4; ++skip) {
        const auto r = find_dts_uhd_sync(std::span(bytes).subspan(skip));
        CHECK(r.status == Status::frame_ready && r.offset == at - skip && !r.required_bytes);
        CHECK(r.full_channel && r.frame_bytes == timed.size() && r.ftoc_bytes == 16);
        CHECK(r.sample_rate == 44100 && r.samples == 1024);
    }

    // A complete header declares 704 bytes of audio containing a second
    // complete AU. Only EOF proves that the outer candidate is truncated.
    auto outer = sync_frame(11, {0x2a, 0x18, 0x03, 0x30, 0xc0}, 0xc5f7, 3);
    outer.insert(outer.end(), timed.begin(), timed.end());
    const auto wait = find_dts_uhd_sync(outer);
    CHECK(wait.status == Status::need_more && !wait.offset && wait.required_bytes == 11 + 3 + 704);
    const auto inner = find_dts_uhd_sync(outer, true);
    CHECK(inner.status == Status::frame_ready && inner.offset == 14 && inner.frame_bytes == timed.size());
    outer.resize(wait.required_bytes);
    const auto whole = find_dts_uhd_sync(outer, true);
    CHECK(whole.status == Status::frame_ready && !whole.offset && whole.frame_bytes == outer.size());
    CHECK(whole.sample_rate == 48000 && whole.samples == 1024);
}

void length_codes() {
    const auto verify = [](std::size_t ftoc, std::size_t md, std::size_t ac,
                           std::initializer_list<std::uint8_t> fields, unsigned crc) {
        const auto bytes = sync_frame(ftoc, fields, crc, md + ac);
        const auto result = ooa::probe_dts_uhd_frame(bytes);
        CHECK(result.status == Status::frame_ready && result.consumed_bytes == bytes.size());
        CHECK(result.frame.ftoc_bytes == ftoc && result.frame.metadata_bytes == md);
        CHECK(result.frame.audio_bytes == ac);
        const auto partial = ooa::probe_dts_uhd_frame(std::span(bytes).first(ftoc));
        CHECK(partial.status == Status::need_more && partial.required_bytes == bytes.size());
    };
    // No space after the ACE size field. The CRC high bit belongs to the checksum.
    verify(11, 3, 704, {0x2a, 0x18, 0x03, 0x30, 0xc0}, 0xc5f7);
    verify(33, 64, 512, {0x80, 0x21, 0x84, 0x00, 0x30}, 0xff07);
    verify(289, 576, 2560, {0xc0, 0x04, 0x30, 0xc0, 0x00, 0x70}, 0xf963);
    verify(1313, 4672, 10752, {0xe0, 0x01, 0x0c, 0x38, 0x00, 0x03, 0xc0}, 0x61c6);
    verify(5408, 32767, 65535, {0xff, 0xff, 0x0c, 0x3e, 0xdb, 0xf3, 0xf5, 0x7f, 0xc0}, 0x8ad3);
}

void malformed_frames() {
    const auto reject = [](const Bytes& bytes) {
        const auto result = ooa::probe_dts_uhd_frame(bytes);
        CHECK(result.status == Status::error && result.consumed_bytes == 0);
        CHECK(!result.error.empty());
    };
    reject({0x64, 0x58, 0x20, 0x25}); // DTS-HD ExSS
    reject({0x40, 0x41, 0x1b, 0xf2, 0x00}); // FTOC shorter than its length field
    auto bad = first;
    bad[8] ^= 1; // Alignment bits are covered by the CRC.
    reject(bad);
    bad = first;
    bad[10] ^= 1;
    reject(bad);
    // Valid CRCs with fields that would extend into the checksum or payload.
    reject(sync_frame(10, {0x26, 0x18, 0x03, 0x20}, 0x8bb4, 64));
    reject(sync_frame(11, {0x2a, 0x1a}, 0xad16, 64));
    reject(sync_frame(11, {0x28, 0x18, 0x03, 0x20, 0x60}, 0x37ed)); // General mix
    reject(sync_frame(11, {0x2a, 0x18, 0x03, 0x40, 0x60}, 0x7844)); // Audio ID 2
    reject(sync_frame(11, {0x2a, 0x18, 0x03, 0x20, 0x64}, 0x33ea)); // XLL PBR
    reject(sync_frame(11, {0x2a, 0x38, 0x03, 0x20, 0x60}, 0x4420)); // 2048 samples
    reject(sync_frame(11, {0x2a, 0x1c, 0x03, 0x20, 0x60}, 0xb99f)); // Unused clock
    reject(sync_frame(11, {0x2a, 0x18, 0x83, 0x20, 0x60}, 0x4834)); // 96 kHz
    reject(sync_frame(11, {0x2a, 0x18, 0x00, 0x20, 0x60}, 0x2a3e)); // Empty metadata
    reject(sync_frame(11, {0x2a, 0x18, 0x03, 0x20}, 0x1fc8)); // Empty audio
    reject(sync_frame(12, {0x2e, 0x18, 0x7d, 0xb8, 0x04, 0x0c}, 0x1180)); // 32768 metadata
    reject(sync_frame(13, {0x32, 0x18, 0x03, 0x3f, 0x58}, 0xd7f9)); // 65536 audio

    ooa::DtsUhdProbe probe;
    CHECK(probe.probe_frame(first).status == Status::frame_ready);
    bad = predictive;
    bad[4] |= 2; // 13-bit size in a 10-bit field.
    CHECK(probe.probe_frame(bad).status == Status::error);
    CHECK(probe.probe_frame(predictive).status == Status::error);
}

} // namespace

int main() try {
    incremental_frames();
    sync_search();
    length_codes();
    malformed_frames();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
