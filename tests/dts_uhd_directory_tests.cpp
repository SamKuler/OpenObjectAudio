// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_directory.hpp>
#include <ooa/dts_uhd_probe.hpp>

#include "../src/dts/uhd_framer.hpp"
#include "dts_uhd_directory_fixture.hpp"
#include "fixtures/dts_uhd_pbr.hpp"
#include <algorithm>

#include <iostream>
#include <string>

namespace {

using ooa::DtsUhdDirectoryProbe;
using Status = ooa::DtsProbeStatus;
using uhd_fixture::Audio;
using uhd_fixture::Bytes;
using uhd_fixture::Presentation;
using uhd_fixture::Pbr;
namespace pbr = dts_uhd_fixture::pbr;
using uhd_fixture::frame;

void check(bool ok, const char* expression, int line) {
    if (!ok) throw std::runtime_error(std::to_string(line) + ": " + expression);
}
#define CHECK(expression) check((expression), #expression, __LINE__)

// Independently packed fields, check words from binascii.crc_hqx(data, 0xffff).
// Long revision 2.63, two differently protected metadata chunks, audio indices
// 17 (type 0x41) and 0 (NULL). The predictive frame reverses their wire order.
const Bytes timed{
    0x40, 0x41, 0x1b, 0xf2, 0x54, 0x03, 0xf5, 0x3f, 0x13, 0x57, 0x9b,
    0xdf, 0x95, 0x04, 0x82, 0x2b, 0x75, 0xa0, 0x18, 0x00, 0xda, 0x9c,
    0x01, 0xe3, 0xe3, 0x73, 0x02, 0xac, 0x01, 0x02, 0x03};
const Bytes predictive{
    0x71, 0xc4, 0x42, 0xe8, 0x28, 0x20, 0xb4, 0x01, 0x00, 0x4b, 0x1a, 0x55, 0x33};

void incremental() {
    DtsUhdDirectoryProbe probe;
    CHECK(probe.probe_frame(predictive).status == Status::error);
    for (const auto* input : {&timed, &predictive}) {
        const bool sync = input == &timed;
        const unsigned ftoc = sync ? 22 : 11;
        for (std::size_t cut = 0; cut < input->size(); ++cut) {
            const auto prefix = std::span(*input).first(cut);
            const auto result = probe.probe_frame(prefix);
            CHECK(result.status == Status::need_more && result.consumed_bytes == 0);
            CHECK(result.required_bytes > cut && result.required_bytes <= input->size());
            if (cut >= ftoc) CHECK(result.required_bytes == input->size());
            if (cut) {
                auto ending = probe;
                CHECK(ending.probe_frame(prefix, true).status == Status::error);
                CHECK(ending.probe_frame(predictive).status == Status::error);
            }
        }
        Bytes joined = *input;
        joined.insert(joined.end(), predictive.begin(), predictive.end());
        const auto result = probe.probe_frame(joined, true);
        CHECK(result.status == Status::frame_ready && result.consumed_bytes == input->size());
        const auto& f = result.frame;
        CHECK(f.frame_bytes == input->size() && f.ftoc_bytes == ftoc && f.sync_frame == sync);
        CHECK(f.presentations.size() == 1 && f.presentations[0].selectable);
        CHECK(f.interactive_limits && f.clock_rate == 44100 && f.frame_duration == 1440);
        CHECK(f.sample_rate == 176400 && f.samples == 5760);
        CHECK(f.audio.size() == 2);
        const auto& signal = f.audio[sync ? 0 : 1];
        const auto& empty = f.audio[sync ? 1 : 0];
        CHECK(signal.index == 17 && signal.id == 0x41 && signal.bytes.size() == (sync ? 3 : 2));
        CHECK(signal.bytes.data() == joined.data() + (sync ? 28 : 11));
        CHECK(empty.index == 0 && empty.id == 0 && empty.bytes.empty());
        if (sync) {
            CHECK(f.time_code == 0xf13579bdfULL && f.metadata.size() == 2);
            CHECK(f.metadata[0].crc_present && f.metadata[0].bytes.size() == 2);
            CHECK(f.metadata[0].bytes.data() == joined.data() + 22);
            CHECK(!f.metadata[1].crc_present && f.metadata[1].bytes.size() == 2);
            CHECK(f.metadata[1].bytes.data() == joined.data() + 26);
        } else {
            CHECK(!f.time_code && f.metadata.empty());
        }
    }
    CHECK(probe.probe_frame({}, true).status == Status::end);
    CHECK(probe.probe_frame(predictive).status == Status::error);
    const Bytes low_clock{0x40, 0x41, 0x1b, 0xf2, 0x2c, 0x03, 0xfb, 0x8c, 0x40, 0x00, 0x91, 0x25};
    const auto low = probe.probe_frame(low_clock);
    CHECK(low.status == Status::frame_ready && low.frame.frame_duration == 3072);
    CHECK(low.frame.clock_rate == 32000 && low.frame.sample_rate == 256000);
    CHECK(low.frame.samples == 24576 && low.frame.audio.empty() && low.frame.metadata.empty());
}

void presentation_lists() {
    // Independently packed Tables 6-15 to 6-17. Four presentations, each
    // explicit list uses a different tier. The last mask is UINT32_MAX.
    const Bytes sync{0x40, 0x41, 0x1b, 0xf2, 0x55, 0x00, 0x10, 0x29, 0xc3, 0xd8, 0x07,
                     0xee, 0x00, 0x00, 0xff, 0xff, 0xdf, 0xdd, 0xe0, 0x00, 0xdb, 0xc7};
    const Bytes update{0x71, 0xc4, 0x42, 0xe8, 0x26, 0x04, 0xe0, 0x00, 0x75, 0xe6};
    const Bytes hold{0x71, 0xc4, 0x42, 0xe8, 0x1c, 0x00, 0x78, 0xe8};
    const auto verify = [](const ooa::DtsUhdDirectoryResult& result, bool updated) {
        CHECK(result.status == Status::frame_ready);
        const auto& p = result.frame.presentations;
        CHECK(p.size() == 4 && !p[0].selectable && p[1].selectable && p[2].selectable && p[3].selectable);
        CHECK(p[1].dependencies == 1 && p[1].explicit_lists == 1 && p[1].object_masks[0] == (updated ? 0u : 1u));
        CHECK(p[2].dependencies == 3 && p[2].explicit_lists == 2 && p[2].object_masks[1] == 17);
        CHECK(p[3].dependencies == 7 && p[3].explicit_lists == 5);
        CHECK(p[3].object_masks[0] == (updated ? 7u : 272u) && p[3].object_masks[2] == UINT32_MAX);
    };
    DtsUhdDirectoryProbe probe;
    const auto original = probe.probe_frame(sync);
    verify(original, false);
    auto copy = probe;
    verify(probe.probe_frame(update), true);
    verify(probe.probe_frame(hold), true);
    verify(copy.probe_frame(hold), false);
    verify(original, false);
    verify(probe.probe_frame(sync), false);
    // The 32-bit payload plus the capacity of the earlier tiers is 2^32.
    const Bytes overflow{0x71, 0xc4, 0x42, 0xe8, 0x30, 0x7f, 0xff, 0xf7, 0xf7, 0x80, 0x00, 0x4b, 0x15};
    CHECK(probe.probe_frame(overflow).status == Status::error);
    CHECK(probe.probe_frame(hold).status == Status::error);
    CHECK(copy.probe_frame(Bytes{0x71, 0xc4, 0x42, 0xe8, 0x1c, 0x7d, 0xd7, 0xd2}).status == Status::error);
}

void presentation_boundaries() {
    DtsUhdDirectoryProbe probe;
    std::vector<Presentation> group;
    for (unsigned i = 0; i < 32; ++i) {
        const auto all = (1u << i) - 1;
        auto& last = group.emplace_back();
        last.dependencies = last.explicit_lists = all;
        for (unsigned k = 0; k < i; ++k) last.object_masks[k] = UINT32_MAX - (32 * i + k);
        const auto data = frame(true, {{1, 2, 3}}, {{11, 0x40, {9}}}, true, 512, 2, 0, group, true);
        const auto result = probe.probe_frame(data);
        CHECK(result.status == Status::frame_ready && result.frame.presentations.size() == i + 1);
        for (unsigned n = 0; n <= i; ++n) {
            const auto& p = result.frame.presentations[n];
            CHECK(p.dependencies == group[n].dependencies && p.explicit_lists == group[n].explicit_lists);
            CHECK(p.object_masks == group[n].object_masks);
        }
        CHECK(result.frame.audio.size() == 1 && result.frame.audio[0].index == 11);
        CHECK(result.frame.audio[0].bytes.data() == data.data() + data.size() - 1);
        CHECK((data.size() - 1) % 4 == 0);
    }
    // A prediction updates the final dependency and changes the audio ID.
    // Until the last byte arrives neither change may escape into the next AU.
    const auto previous = group[31].object_masks[30];
    group[31].updates = 1u << 30;
    group[31].object_masks[30] = 0x80000000u;
    const auto data = frame(false, {{1}}, {{11, 0x41, {2, 3}}}, true, 512, 2, 0, group);
    group[31].updates = 0;
    const auto hold = frame(false, {}, {{11, 0x41, {1}, false}}, false, 512, 2, 0, group);
    const auto partial = probe.probe_frame(std::span(data).first(data.size() - 1));
    CHECK(partial.status == Status::need_more && partial.required_bytes == data.size());
    const auto before = probe.probe_frame(hold);
    CHECK(before.frame.presentations.at(31).object_masks[30] == previous && before.frame.audio.at(0).id == 0x40);
    CHECK(probe.probe_frame(data).status == Status::frame_ready);
    const auto after = probe.probe_frame(hold);
    CHECK(after.frame.presentations.at(31).object_masks == group[31].object_masks && after.frame.audio.at(0).id == 0x41);
    auto corrupted = data;
    corrupted[data.size() - 3] ^= 1; // Metadata CRC, after all explicit lists.
    CHECK(probe.probe_frame(corrupted).status == Status::error);
    CHECK(probe.probe_frame(hold).status == Status::error);

    // Selection is a playback decision. Preserve the signalled flags.
    for (unsigned n : {1u, 4u}) {
        const std::vector<Presentation> unavailable(n, Presentation{false});
        const auto fresh = probe.probe_frame(frame(true, {}, {}, false, 512, 2, 0, unavailable));
        CHECK(fresh.status == Status::frame_ready && fresh.frame.presentations.size() == n);
        for (const auto& p : fresh.frame.presentations)
            CHECK(!p.selectable && !p.dependencies && !p.explicit_lists);
    }
}

void index_lifetime() {
    const auto first = frame(true, {{1, 2}}, {{5, 0x40, {3}}, {255, 0x41, {4}}}, true);
    const auto inherit = frame(false, {}, {{255, 0x41, {5}, false}});
    const auto change = frame(false, {{1}}, {{255, 0x40, {7}}, {1, 0x41, {8}}}, true);
    DtsUhdDirectoryProbe probe;
    CHECK(probe.probe_frame(first).status == Status::frame_ready);
    CHECK(probe.probe_frame(std::span(change).first(change.size() - 1)).status == Status::need_more);
    CHECK(probe.probe_frame(inherit).frame.audio.at(0).id == 0x41);
    const auto update = probe.probe_frame(change);
    CHECK(update.status == Status::frame_ready && update.frame.metadata.at(0).bytes.size() == 1);
    CHECK(probe.probe_frame(inherit).frame.audio.at(0).id == 0x40);
    // The previous frame omitted index 1; a new appearance must signal the ID.
    CHECK(probe.probe_frame(frame(false, {}, {{1, 0x41, {9}, false}})).status == Status::error);
    CHECK(probe.probe_frame(inherit).status == Status::error);
    CHECK(probe.probe_frame(first).status == Status::frame_ready);
    probe.reset();
    CHECK(probe.probe_frame(inherit).status == Status::error);
}

void malformed() {
    const auto reject = [](const Bytes& bytes) {
        const auto result = DtsUhdDirectoryProbe{}.probe_frame(bytes);
        CHECK(result.status == Status::error && result.consumed_bytes == 0);
        CHECK(result.frame.metadata.empty() && result.frame.audio.empty());
    };
    for (unsigned pos : {19U, 21U, 22U, 25U}) {
        auto bad = timed;
        bad[pos] ^= 1; // FTOC alignment, FTOC CRC, metadata, metadata CRC.
        reject(bad);
    }
    // Isolate control fields with a fresh CRC over the modified header.
    const auto altered = [&](unsigned pos, unsigned mask) {
        uhd_fixture::Bits b;
        b.data.assign(timed.begin(), timed.begin() + 20);
        b.data[pos] ^= static_cast<std::uint8_t>(mask);
        b.crc();
        b.data.insert(b.data.end(), timed.begin() + 22, timed.end());
        reject(b.data);
    };
    altered(4, 2);    // Full channel-based mix.
    altered(5, 4);    // Major version 3.
    altered(6, 8);    // Reserved base duration.
    altered(7, 0x40); // Unused clock.
    altered(19, 0x10); // Peak bit rate smoothing.
    // Valid checksum, 33 nonselectable presentations, then no chunks.
    reject({0x40, 0x41, 0x1b, 0xf2, 0x3d, 0x00, 0x10, 0x3a, 0xc0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x2a, 0x6d});
    // The last dependency list flag and the 32-bit mask run past the FTOC.
    reject({0x40, 0x41, 0x1b, 0xf2, 0x49, 0x00, 0x10, 0x3a, 0x80, 0x00,
            0x00, 0x00, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xe6, 0xb9});
    reject({0x40, 0x41, 0x1b, 0xf2, 0x2d, 0x00, 0x10, 0x28, 0x7f, 0xf0, 0x3b, 0x4a});
    // Valid FTOC CRC but no room for the end of the time code or the PBR flag.
    reject({0x40, 0x41, 0x1b, 0xf2, 0x34, 0x03, 0xf5, 0x3f, 0x13, 0x57, 0x9b, 0xd0, 0x06, 0xe9});
    reject({0x40, 0x41, 0x1b, 0xf2, 0x31, 0x00, 0x10, 0x10, 0x70, 0x04, 0x01, 0xe2, 0x17, 0x00});
    reject(frame(true, {{}}, {}, true)); // Only the checksum, no metadata ID.
    reject(frame(true, {Bytes(32768)}, {}));
    reject(frame(true, {}, {{1, 1, {}}}));
    reject(frame(true, {}, {{1, 1, Bytes(65536)}}));
    reject(frame(true, {}, {{1, 0, {}}, {1, 1, {1}}}));
    reject(frame(true, {}, {{256, 1, {1}}}));
    reject(frame(true, {}, {{1, 256, {1}}}));
    reject(frame(true, std::vector<Bytes>(256, {1}), {}));
    reject(frame(true, {}, std::vector<Audio>(256, {0, 0, {}})));

    DtsUhdDirectoryProbe probe;
    CHECK(probe.probe_frame(timed).status == Status::frame_ready);
    auto bad = predictive;
    bad[10] ^= 1;
    CHECK(probe.probe_frame(bad).status == Status::error);
    CHECK(probe.probe_frame(predictive).status == Status::error);
}

void buffered_sync_search() {
    const auto original = ooa::find_dts_uhd_sync(timed);
    CHECK(original.status == Status::frame_ready && !original.full_channel && original.ftoc_bytes == 22);
    CHECK(original.sample_rate == 176400 && original.samples == 5760 && original.frame_bytes == timed.size());
    auto bytes = timed;
    bytes[22] ^= 1; // Correct FTOC, corrupt protected metadata.
    bytes.insert(bytes.end(), predictive.begin(), predictive.end());
    bytes.push_back(0x55); // PBR aligns to the AU, not to the search window.
    const auto at = bytes.size();
    // Only eight bytes of the future XLL frame are physically present.
    const auto packets = pbr::prefetch(2, {2, 2, 14});
    const auto& packet = packets.front();
    bytes.insert(bytes.end(), packet.begin(), packet.end() - 1);
    const auto wait = ooa::find_dts_uhd_sync(bytes);
    CHECK(wait.status == Status::need_more && wait.offset == at && wait.required_bytes == packet.size());
    bytes.push_back(packet.back());
    const auto found = ooa::find_dts_uhd_sync(bytes, true);
    CHECK(found.status == Status::frame_ready && found.offset == at && !found.required_bytes);
    CHECK(!found.full_channel && found.frame_bytes == packet.size());
    CHECK(found.sample_rate == 192000 && found.samples == 2048);
}

void buffered_payloads() {
    for (unsigned delay : {0u, 1u, 2u}) {
        auto packets = pbr::prefetch(delay);
        DtsUhdDirectoryProbe probe;
        ooa::DtsUhdDirectory retained;
        for (unsigned au = 0; au < packets.size(); ++au) {
            auto& packet = packets[au];
            for (auto cut : {std::size_t{5}, packet.size() - 1}) {
                const auto incomplete = probe.probe_frame(std::span(packet).first(cut));
                CHECK(incomplete.status == Status::need_more);
                CHECK(incomplete.required_bytes > cut && incomplete.required_bytes <= packet.size());
                CHECK(probe.waiting_for_xll() == (au && au <= delay));
            }
            const auto result = probe.probe_frame(packet);
            CHECK(result.status == Status::frame_ready && result.consumed_bytes == packet.size());
            const auto& frame = result.frame;
            CHECK(frame.pbr && frame.pbr->muted == (au < delay));
            CHECK(frame.audio.size() == 2 && frame.audio[0].id == 0x40 && frame.audio[1].id == 0x41);
            if (au < delay) {
                CHECK(frame.audio[0].bytes.empty() && frame.audio[1].bytes.empty());
                CHECK(frame.pbr->buffered_bytes == (au ? 512 : 8));
            } else {
                const auto expected = pbr::audio(au);
                CHECK(std::ranges::equal(frame.audio[0].bytes, std::span(expected).first(16)));
                CHECK(std::ranges::equal(frame.audio[1].bytes, std::span(expected).subspan(16)));
                if (au == delay) retained = frame;
            }
        }
        probe.reset();
        packets.clear();
        const auto expected = pbr::audio(delay);
        CHECK(std::ranges::equal(retained.audio[1].bytes, std::span(expected).subspan(16)));
    }

    // A cold seek to the next FTOC sync skips the tail of logical AU 4.
    // A continuous reader consumes it. Both reach the same AU 5.
    const auto packets = pbr::units();
    DtsUhdDirectoryProbe continuous;
    for (unsigned au = 0; au < 4; ++au)
        CHECK(continuous.probe_frame(packets[au]).status == Status::frame_ready);
    auto cold = continuous;
    cold.reset();
    const auto warm = continuous.probe_frame(packets[4]);
    const auto wait = cold.probe_frame(packets[4]);
    CHECK(warm.status == Status::frame_ready && !warm.frame.pbr->muted);
    CHECK(wait.status == Status::frame_ready && wait.frame.pbr->muted);
    const auto a = continuous.probe_frame(packets[5]);
    const auto b = cold.probe_frame(packets[5]);
    CHECK(a.status == Status::frame_ready && b.status == Status::frame_ready);
    CHECK(!a.frame.pbr->muted && !b.frame.pbr->muted);
    CHECK(std::ranges::equal(a.frame.audio[1].bytes, b.frame.audio[1].bytes));
    CHECK(continuous.probe_frame(packets[6]).frame.pbr->buffered_bytes == 2076);
    auto detached = continuous;
    CHECK(continuous.probe_frame({}, true).status == Status::end);
    const auto tail = detached.probe_frame(packets[7]);
    CHECK(tail.status == Status::frame_ready && tail.frame.pbr->payload_bytes == 4);
    CHECK(tail.frame.pbr->buffered_bytes == 0);
}

void pbr_bounds() {
    const auto source = pbr::audio(0);
    auto repeated = [&](unsigned length) {
        Bytes bytes;
        while (bytes.size() < length) bytes.insert(bytes.end(), source.begin(), source.end());
        bytes.resize(length);
        return bytes;
    };
    // The 18-bit payload length can include both the current XLL frame
    // and the full 128 KiB of future data.
    const auto now = static_cast<unsigned>(source.size());
    DtsUhdDirectoryProbe probe;
    const auto current = pbr::packet(0, Pbr{repeated(now + 131072), 0});
    const auto full = probe.probe_frame(current);
    CHECK(full.status == Status::frame_ready && full.frame.pbr->buffered_bytes == 131072);
    CHECK(full.frame.pbr->payload_bytes == now + 131072);
    CHECK(ooa::dts::UhdFramer{}.inspect_extent(current).error.empty());
    CHECK(ooa::dts::UhdFramer{}.inspect_extent(pbr::packet(0, Pbr{repeated(131072), 0, 1})).error.empty());
    const auto reject = [](Pbr data, std::string_view reason) {
        const auto bytes = pbr::packet(0, std::move(data));
        const auto parsed = DtsUhdDirectoryProbe{}.probe_frame(bytes, true);
        CHECK(parsed.status == Status::error && parsed.error == reason);
    };
    for (unsigned delay : {0u, 1u}) {
        Pbr over{repeated((delay ? 0 : now) + 131076), 0, delay};
        CHECK(ooa::dts::UhdFramer{}.inspect_extent(pbr::packet(0, over)).error == "dts_uhd_pbr_capacity");
        reject(std::move(over), "dts_uhd_pbr_capacity");
    }
    reject({source, 0, 0, 64}, "unsupported_dts_uhd_pbr_capacity");
    reject({source, now}, "invalid_dts_uhd_pbr_offset");
    reject({repeated(now - 4), 0}, "truncated_dts_uhd_pbr_audio");
    auto corrupt = source;
    corrupt[10] ^= 1;
    reject({corrupt, 0, 1}, "dts_uhd_xll_header_crc");
    // A sync-like word in the residual payload cannot become a new
    // frame boundary, even when explicitly signalled by a later packet.
    auto first = source;
    first.resize(8);
    probe.reset();
    CHECK(probe.probe_frame(pbr::packet(0, Pbr{first, 0, 1})).status == Status::frame_ready);
    Bytes rest(source.begin() + 8, source.end());
    std::copy_n(source.begin(), 4, rest.begin() + 100);
    CHECK(probe.probe_frame(pbr::packet(1, Pbr{rest, 100})).error == "invalid_dts_uhd_pbr_offset");
    CHECK(!probe.waiting_for_xll());
    CHECK(probe.probe_frame(pbr::packet(1, Pbr{rest})).status == Status::error);
}

void pbr_due_time() {
    // Two presentations share the frame's audio directory. The logical
    // size counts the header and channel set once, plus a null chunk.
    const auto xll = pbr::audio(2);
    const auto packet = [&](bool sync, Pbr data) {
        return frame(sync, {}, {{2, 0x40, Bytes(xll.begin(), xll.begin() + 16), sync},
                                {3, 0x41, Bytes(xll.begin() + 16, xll.end()), sync},
                                {7, 0, {}, sync}}, false, 512, 2, 0,
                     {Presentation{}, Presentation{true, 1}}, false, false, std::move(data));
    };
    ooa::dts::UhdFramer reader;
    const auto accept = [&](const Bytes& bytes) {
        const auto extent = reader.inspect_extent(bytes);
        CHECK(extent.error.empty() && extent.frame_bytes == bytes.size());
        const auto result = reader.probe(bytes, true);
        CHECK(result.error.empty() && result.consumed_bytes == bytes.size());
    };
    // Eight bytes preceding the first sync are discarded on acquisition.
    Bytes lead(8);
    lead.insert(lead.end(), xll.begin(), xll.begin() + 8);
    const auto first = packet(true, {lead, 8, 2});
    accept(first);
    accept(packet(false, {Bytes(xll.begin() + 8, xll.begin() + 512)}));
    CHECK(reader.finish() == "truncated_dts_uhd_initial_delay");
    const auto short_tail = packet(false, {Bytes(xll.begin() + 512, xll.end() - 4)});
    CHECK(reader.inspect_extent(short_tail).error == "truncated_dts_uhd_pbr_audio");
    // Looking at the incomplete candidate must leave the exact fill usable.
    accept(packet(false, {Bytes(xll.begin() + 512, xll.end())}));
    CHECK(reader.finish().empty());
    // The advertised two-frame delay is for a fresh acquisition. The
    // continuous reader already owes a whole frame on this sync AU.
    CHECK(reader.inspect_extent(first).error == "truncated_dts_uhd_pbr_audio");
    CHECK(ooa::dts::UhdFramer{}.inspect_extent(first).error.empty());
    accept(packet(true, {xll, 0}));
}

void pbr_oldest_header() {
    auto [common, set] = dts_uhd_fixture::xll(512);
    const auto current = pbr::audio(0);
    auto [future, long_set] = dts_uhd_fixture::xll(4096);
    future.insert(future.end(), long_set.begin(), long_set.end());
    const auto packet = [&](Pbr data, unsigned size, unsigned ticks = 512, unsigned header = 16,
                            unsigned type = 0x41) {
        std::vector<Audio> chunks{{7, 0, {}}};
        if (size) {
            chunks.push_back({2, 0x40, Bytes(header)});
            chunks.push_back({3, type, Bytes(size - header)});
        }
        return frame(true, {}, chunks, false, ticks, 2, 0, {Presentation{}}, false, false, std::move(data));
    };
    const auto examine = [](ooa::dts::UhdFramer reader, const Bytes& data, std::string_view expected) {
        auto extent = reader.inspect_extent(std::span(data).first(64));
        auto error = extent.error;
        for (std::size_t n = 1; error.empty() && n <= data.size(); ++n) {
            error = reader.check_pbr_header(extent, std::span(data).first(n));
            if (!error.empty()) CHECK(n <= 64);
        }
        CHECK(error == expected);
        const auto full = reader.probe(data, true);
        CHECK(full.error == expected);
        if (expected.empty()) CHECK(full.consumed_bytes == data.size());
    };
    const auto size = static_cast<unsigned>(common.size() + set.size());
    const auto mismatch = "invalid_dts_uhd_xll_extent";
    for (const unsigned held : {0u, 4u, 8u, 16u, 512u, size}) {
        // The marker points at the 4096-tick frame when the 512-tick
        // frame already started in the previous AU.
        ooa::dts::UhdFramer reader;
        if (held) {
            Bytes lead = current;
            lead.insert(lead.end(), current.begin(), current.begin() + held);
            CHECK(reader.probe(packet({lead, 0}, size), true).error.empty());
        }
        Bytes body(current.begin() + held, current.end());
        body.insert(body.end(), future.begin(), future.end());
        const Pbr payload{body, held ? size - held : 0, held ? 1u : 0u};
        examine(reader, packet(payload, size), {});
        examine(reader, packet(payload, size - 4), mismatch);
        examine(reader, packet(payload, size + 4), mismatch);
        // Preserve the byte totals and the protected XLL data. Only
        // the current directory's clock or chunk boundaries disagree.
        examine(reader, packet(payload, size, 1024), "invalid_dts_uhd_xll_duration");
        examine(reader, packet(payload, size, 512, 17), "invalid_dts_uhd_xll_header_size");
        examine(reader, packet(payload, size, 512, 16, 0x42), mismatch);
    }
    examine({}, packet({current, 0}, 0), "truncated_dts_uhd_pbr_audio");
    examine({}, packet({current, 0, 1}, 0), {});
    examine({}, packet({current, 0, 1}, size - 4), {});
    examine({}, packet({current, 0, 1}, size, 1024), {});
    // A directory listing the same lengths and set count in reverse
    // would expose residual data as the recovered header.
    const auto reversed = frame(true, {}, {{3, 0x41, set}, {2, 0x40, common}}, false, 512, 2, 0,
                                {Presentation{}}, false, false, Pbr{current, 0});
    examine({}, reversed, "invalid_dts_uhd_xll_header_size");
    ooa::dts::UhdFramer active;
    CHECK(active.probe(packet({current, 0}, size), true).error.empty());
    examine(active, packet({current}, size), "invalid_dts_uhd_pbr_offset");
    examine({}, packet({current}, size), {}); // Waiting for the first marker.
}

void direct_xll_clock() {
    auto [header, set] = dts_uhd_fixture::xll(512);
    const auto inspect = [&](unsigned ticks, unsigned type, std::string_view error) {
        const auto au = frame(true, {{1, 2}}, {{2, 0x40, header}, {9, 0, {}}, {3, type, set}}, true, ticks);
        // A directory probe can still index ordinary opaque audio. The
        // Type IV transport promises a clock matching the XLL header.
        const auto probe = DtsUhdDirectoryProbe{}.probe_frame(au, true);
        CHECK(probe.status == Status::frame_ready && probe.frame.audio[1].bytes.empty());
        ooa::dts::UhdFramer transport;
        const auto boundary = au.size() - set.size();
        auto extent = transport.inspect_extent(std::span(au).first(probe.frame.ftoc_bytes));
        CHECK(extent.error.empty());
        CHECK(extent.check_headers(std::span(au).first(boundary - 1)).empty());
        CHECK(extent.check_headers(std::span(au).first(boundary)) == error);
        CHECK(transport.probe(au, true).error == error);
    };
    inspect(512, 0x41, {});
    inspect(1024, 0x41, "invalid_dts_uhd_xll_duration");
    inspect(512, 0x42, "invalid_dts_uhd_xll_extent");
    set.push_back(0);
    inspect(512, 0x41, "invalid_dts_uhd_xll_extent");
    set.pop_back();
    header.push_back(set.front());
    set.erase(set.begin());
    inspect(512, 0x41, "invalid_dts_uhd_xll_header_size");
}

void prefetched_set_clock() {
    // A first 48 kHz AU prefetches the next 16-byte common header and
    // part or all of its 8-byte stereo subheader. Only the next FTOC
    // can bind that set to its clock and chunk boundary.
    const auto first = pbr::audio(0);
    for (unsigned code : {12u, 6u}) {
        const auto next = pbr::audio(1, {2, 0, code});
        for (unsigned held : {16u, 17u, 20u, 23u, 24u, 512u}) {
            ooa::dts::UhdFramer reader;
            auto lead = first;
            lead.insert(lead.end(), next.begin(), next.begin() + held);
            const auto preceding = pbr::packet(0, Pbr{std::move(lead), 0});
            CHECK(reader.probe(preceding, true).error.empty());
            const auto rest = pbr::packet(1, Pbr{Bytes(next.begin() + held, next.end())});
            auto extent = reader.inspect_extent(rest);
            CHECK(extent.error.empty() && extent.frame_bytes == rest.size());
            const auto ftoc = 1 + (rest[4] >> 2); // Five-bit length tier in these predictions.
            const auto boundary = held < 24 ? rest.size() - (next.size() - 24) : ftoc;
            const auto expected = code == 12 ? "" : "invalid_dts_uhd_xll_set_rate";
            const auto bytes = std::span(rest);
            if (held < 24) CHECK(reader.check_set_clocks(extent, bytes.first(boundary - 1)).empty());
            CHECK(reader.check_pbr_header(extent, bytes.first(boundary)).empty());
            CHECK(reader.check_set_clocks(extent, bytes.first(boundary)) == expected);
            CHECK(reader.probe(rest, true).error == expected);
        }
    }
}

void maximum_fields() {
    std::vector<Bytes> metadata(255, {1});
    metadata.back().resize(32765);
    std::vector<Audio> audio;
    for (unsigned i = 1; i <= 255; ++i) audio.push_back({i, i, {0x33}});
    audio.back().bytes.resize(65535, 0x44);
    const auto bytes = frame(true, metadata, audio, true, 1024);
    const auto result = DtsUhdDirectoryProbe{}.probe_frame(bytes);
    CHECK(result.status == Status::frame_ready && result.consumed_bytes == bytes.size());
    CHECK(result.frame.samples == 1024 && result.frame.sample_rate == 48000);
    CHECK(result.frame.metadata.size() == 255 && result.frame.audio.size() == 255);
    CHECK(result.frame.metadata.back().bytes.size() == 32765);
    CHECK(result.frame.audio.back().bytes.size() == 65535 && result.frame.audio.back().id == 255);
    CHECK(result.frame.audio.back().bytes.back() == 0x44);
}

} // namespace

int main() try {
    incremental();
    presentation_lists();
    presentation_boundaries();
    index_lifetime();
    malformed();
    maximum_fields();
    buffered_sync_search();
    buffered_payloads();
    pbr_bounds();
    pbr_due_time();
    direct_xll_clock();
    prefetched_set_clock();
    pbr_oldest_header();
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
