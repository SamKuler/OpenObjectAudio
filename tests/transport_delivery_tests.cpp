// SPDX-License-Identifier: Apache-2.0
#include <ooa/iec61937.hpp>
#include <ooa/transport.h>
#include "dts_uhd_directory_fixture.hpp"
#include "fixtures/dts_audio.hpp"
#include "fixtures/ffmpeg/dependent_frame.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <span>
#include <thread>
#include <utility>
#include <vector>

namespace {
// Count only the calling thread. The producer can allocate while a read runs.
thread_local std::size_t allocations{}, releases{};

// The host creates its handle with nothrow new. Route both allocation
// forms through the same counter and the allocator paired with free.
void* allocate(std::size_t size) noexcept {
    ++allocations;
    return std::malloc(size ? size : 1);
}
}

void* operator new(std::size_t size) {
    if (auto* p = allocate(size)) return p;
    throw std::bad_alloc();
}
void operator delete(void* p) noexcept {
    if (p) ++releases;
    std::free(p);
}
void* operator new[](std::size_t size) { return ::operator new(size); }
void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return allocate(size); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return allocate(size); }
void operator delete[](void* p) noexcept { ::operator delete(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { ::operator delete(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { ::operator delete(p); }
void operator delete(void* p, std::size_t) noexcept { ::operator delete(p); }
void operator delete[](void* p, std::size_t) noexcept { ::operator delete(p); }

namespace {
using dts_fixture::Bytes;
using Units = std::vector<Bytes>;
using Clock = std::chrono::steady_clock;
ooa_transport_api_v1 api{};

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
    std::exit(EXIT_FAILURE); \
} } while (false)

// Mono Core at 384 kb/s. Each 256-sample subframe contains an independently
// identifiable sequence of signed samples in the first subband.
Bytes core(unsigned samples, unsigned tag) {
    dts_fixture::Bits b;
    b.put(32, 0x7ffe8001); b.put(7, 0x7e); b.put(7, samples / 32 - 1); b.put(14, samples - 1);
    b.put(6, 0); b.put(4, 13); b.put(5, 10); b.put(14, 0); b.put(4, 7); b.put(11, 0);
    b.put(4, samples / 256 - 1); b.put(3, 0);
    b.put(5, 0); b.put(5, 1); b.put(5, 0); b.put(3, 6); b.put(3, 6); b.put(24, 0xffffff);
    for (unsigned sf = 0; sf < samples / 256; ++sf) {
        b.put(7, 0); b.put(10, 11 << 5); b.put(7, 110);
        for (unsigned i = 0; i < 8; ++i) b.put(8, tag + 8 * sf + i);
        b.put(16, 0xffff);
    }
    b.data.resize(samples);
    return b.data;
}

// The 48 kHz major sync starts at tick -40. Each following AU starts
// 32 bytes before a MAT trailer, closing two periods and leaving a tail.
Units mat() {
    Units units{{0x80, 0x1b, 0xff, 0xd8, 0xf8, 0x72, 0x6f, 0xba, 0, 7, 0x80, 0x0f, 0xb7, 0x52, 0, 0,
                 0, 0, 0x8c, 0x7f, 0x10, 0x14, 0, 0, 0, 0, 0, 0, 0, 0, 0x4c, 0xa0, 0x20, 0x0a,
                 0xf1, 0xea, 0, 0, 1, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0xd2, 0x80, 0xf3, 0xd8}};
    for (unsigned i = 0; i < 40; ++i) {
        const auto timing = static_cast<std::uint16_t>(1879 + i * 1920);
        dts_fixture::Bits b;
        b.put(16, 150); b.put(16, timing); b.put(16, 0x4093);
        unsigned parity = 15;
        for (auto byte : b.data) parity ^= byte ^ (byte >> 4);
        b.data[0] |= static_cast<std::uint8_t>(parity << 4);
        for (unsigned j = 6; j < 300; ++j) b.put(8, i + j);
        units.push_back(std::move(b.data));
    }
    return units;
}

// Zero selects the configurable multi-burst constructor in this harness.
constexpr unsigned uhd = 0;

ooa_transport* create(unsigned format) {
    ooa_transport* handle{};
    const auto status = format == uhd ? api.create_dts_uhd(8, 8, 2, &handle) : api.create(format, &handle);
    CHECK(status == OOA_TRANSPORT_OK);
    return handle;
}

ooa_transport_status submit(ooa_transport* h, const Bytes& unit, ooa_transport_sequence& result) {
    if (!unit.empty()) return api.push_sequence(h, unit.data(), static_cast<std::uint32_t>(unit.size()), &result);
    ooa_transport_result tail{};
    const auto status = api.finish(h, &tail);
    result.burst_count = tail.burst_count;
    for (unsigned i = 0; i < tail.burst_count; ++i) result.bursts[i] = tail.bursts[i];
    return status;
}

struct Reference {
    Bytes bytes;
    std::uint32_t rate{}, channels{}, first_period{};

    Reference(unsigned format, const Units& units) {
        const auto before = allocations;
        auto* h = create(format);
        CHECK(allocations != before); // Confirm the linked host uses the counted allocation functions.
        for (const auto& unit : units) {
            ooa_transport_sequence result{};
            CHECK(submit(h, unit, result) == OOA_TRANSPORT_OK);
            for (const auto& b : std::span(result.bursts, result.burst_count)) {
                if (bytes.empty()) {
                    rate = b.carrier_rate_hz;
                    channels = b.carrier_channels;
                    first_period = b.carrier_frames;
                }
                CHECK(rate == b.carrier_rate_hz && channels == b.carrier_channels);
                CHECK(b.byte_count == 2 * channels * b.carrier_frames);
                bytes.insert(bytes.end(), b.bytes, b.bytes + b.byte_count);
            }
        }
        const auto prior = releases;
        api.destroy(h);
        CHECK(releases != prior && first_period);
    }
};

struct Consumer {
    ooa_transport* handle;
    const Reference& reference;
    std::span<const unsigned> eac3_flags{};
    std::size_t cursor{};
    std::array<std::uint8_t, 65537> buffer{};

    ooa_transport_status read(std::uint32_t capacity) {
        CHECK(capacity < buffer.size());
        std::memset(buffer.data(), 0xa5, capacity + 1);
        ooa_transport_delivery d{1, 1, 1, 1, 1};
        ooa_transport_period period{};
        ooa_transport_period_info info{};
        const auto a = allocations, r = releases;
        const auto peeked = api.peek_output(handle, &period);
        const auto inspected = api.peek_output_info(handle, &info);
        const auto status = api.read_output(handle, buffer.data(), capacity, &d);
        CHECK(allocations == a && releases == r);
        // Only a previously empty queue can acquire data between these calls.
        if (peeked == OOA_TRANSPORT_OK) {
            CHECK(inspected == peeked && info.period.first_carrier_frame == period.first_carrier_frame);
            CHECK(info.flags == (eac3_flags.empty() ? 0 : eac3_flags[cursor / 24576]));
            CHECK(period.first_carrier_frame == cursor / (2 * reference.channels));
            CHECK(period.carrier_channels == reference.channels && period.carrier_rate_hz == reference.rate);
            CHECK(status == OOA_TRANSPORT_OK || status == OOA_TRANSPORT_INVALID_ARGUMENT);
        } else if (peeked != OOA_TRANSPORT_NEED_INPUT) CHECK(status == peeked);
        CHECK(d.byte_count <= capacity);
        for (auto i = d.byte_count; i <= capacity; ++i) CHECK(buffer[i] == 0xa5);
        if (status == OOA_TRANSPORT_OK) {
            const auto stride = 2 * reference.channels;
            CHECK(d.carrier_channels == reference.channels && d.carrier_rate_hz == reference.rate);
            CHECK(d.first_carrier_frame == cursor / stride && d.carrier_frames > 0);
            CHECK(d.byte_count == std::size_t{d.carrier_frames} * stride && cursor + d.byte_count <= reference.bytes.size());
            CHECK(std::memcmp(buffer.data(), reference.bytes.data() + cursor, d.byte_count) == 0);
            cursor += d.byte_count;
        } else {
            CHECK(!d.first_carrier_frame && !d.carrier_frames && !d.byte_count && !d.carrier_channels && !d.carrier_rate_hz);
        }
        return status;
    }
};

// Tables 7-2 and 7-7. One mono Core spanning two 512-sample ExSS AUs.
Bytes core_piece(std::span<const std::uint8_t> payload, bool sync) {
    const auto size = static_cast<unsigned>(payload.size());
    dts_fixture::Bits b;
    b.put(32, 0x64582025); b.put(11, 0); b.put(8, 35); b.put(16, 35 + size);
    b.put(1, 1); b.put(2, 2); b.put(10, 0); // Static fields, 48 kHz, 512 samples.
    b.put(1, 1); b.put(8, 1); b.put(1, 0); b.put(16, size - 1);
    const auto end = b.count + 16 * 8;
    b.put(9, 15); b.put(6, 0); b.put(5, 23); b.put(4, 12); b.put(8, 0);
    b.put(2, 3); b.put(2, 0); b.put(4, 1); b.put(7, 0);
    b.put(12, 0x10); b.put(14, size - 1); b.put(1, sync);
    if (sync) b.put(2, 1);
    while (b.count < end) b.put(1, 0);
    b.put(1, 1); b.put(5, 0); // Backward-compatible Core in asset 0.
    b.data.resize(34);
    b.crc(5);
    if (sync) {
        b.data.insert(b.data.end(), {0x02, 0xb0, 0x92, 0x61});
        payload = payload.subspan(4);
    }
    b.data.insert(b.data.end(), payload.begin(), payload.end());
    return b.data;
}

void compatible_span() {
    const auto source = core(1024, 31);
    const auto first = core_piece(std::span(source).first(8), true);
    const auto last = core_piece(std::span(source).subspan(8), false);
    CHECK(!ooa::pack_iec61937_dts_compatible(first, 0).error.empty());
    CHECK(!ooa::pack_iec61937_dts_compatible(last, 0).error.empty());
    const Reference reference(OOA_TRANSPORT_DTS_CORE, {source, source});
    ooa_transport* h{};
    CHECK(api.create_dts_compatible(0, &h) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(h, 1) == OOA_TRANSPORT_OK);
    Consumer consumer{h, reference};
    ooa_transport_sequence result{};
    CHECK(submit(h, first, result) == OOA_TRANSPORT_OK && !result.burst_count);
    CHECK(consumer.read(128) == OOA_TRANSPORT_NEED_INPUT);
    ooa_transport_result out{};
    CHECK(api.finish(h, &out) == OOA_TRANSPORT_REJECTED && !out.burst_count);
    CHECK(out.error_offset == first.size() && out.error);
    CHECK(submit(h, last, result) == OOA_TRANSPORT_INVALID_STATE);
    CHECK(api.reset(h) == OOA_TRANSPORT_OK);
    CHECK(submit(h, first, result) == OOA_TRANSPORT_OK);
    CHECK(api.reset(h) == OOA_TRANSPORT_OK);
    CHECK(submit(h, last, result) == OOA_TRANSPORT_REJECTED);

    CHECK(api.reset(h) == OOA_TRANSPORT_OK);
    for (unsigned i = 0; i < 2; ++i) {
        auto borrowed = first;
        CHECK(submit(h, borrowed, result) == OOA_TRANSPORT_OK && !result.burst_count);
        std::memset(borrowed.data(), 0, borrowed.size()); // The prefix belongs to the worker.
        CHECK(api.push(h, last.data(), last.size(), &out) == OOA_TRANSPORT_OK);
        CHECK(out.burst_count == 1 && out.bursts[0].pc == 12 && out.bursts[0].carrier_frames == 1024);
        if (!i) {
            CHECK(submit(h, first, result) == OOA_TRANSPORT_OUTPUT_FULL && !result.burst_count);
            CHECK(consumer.read(4096) == OOA_TRANSPORT_OK);
        }
    }
    CHECK(api.finish(h, &out) == OOA_TRANSPORT_OK && !out.burst_count);
    CHECK(consumer.read(4096) == OOA_TRANSPORT_OK && consumer.cursor == reference.bytes.size());
    CHECK(consumer.read(4096) == OOA_TRANSPORT_END);
    api.destroy(h);
}

// Fill all eight periods exactly, then exceed the sequence budget by a byte.
// Each opaque chunk keeps its final variable-width length tier.
void multi_capacity() {
    constexpr unsigned capacity = 8 * (32768 - 16 - 1);
    std::vector<uhd_fixture::Audio> chunks;
    for (unsigned i = 0; i < 4; ++i)
        chunks.push_back({i, 0x40, Bytes(65535, static_cast<std::uint8_t>(i + 1))});
    const auto make = [&] { return uhd_fixture::frame(true, {}, chunks, false, 4096, 2, 2); };
    chunks.back().bytes.resize(65535 - (make().size() - capacity));
    const auto au = make();
    CHECK(au.size() == capacity);
    auto* handle = create(uhd);
    ooa_transport_sequence result{};
    CHECK(submit(handle, au, result) == OOA_TRANSPORT_OK && result.burst_count == 8);
    std::size_t cursor{};
    for (const auto& burst : result.bursts) {
        CHECK(burst.byte_count == 32768 && burst.pd == 32752);
        for (unsigned i = 1; i < burst.pd; ++i) CHECK(burst.bytes[8 + (i ^ 1)] == au[cursor++]);
    }
    CHECK(cursor == au.size());
    chunks.back().bytes.push_back(0);
    CHECK(submit(handle, make(), result) == OOA_TRANSPORT_REJECTED);
    CHECK(!result.burst_count && result.error_offset == capacity);
    api.destroy(handle);
}

void transfer(unsigned format, Units units, std::span<const unsigned> eac3_flags = {}) {
    units.emplace_back(); // finish
    const Reference ref(format, units);
    auto* h = create(format);
    CHECK(api.prepare_output(h, format == uhd ? 11 : 3) == OOA_TRANSPORT_OK);
    Consumer consumer{h, ref, eac3_flags};
    const auto stride = 2 * ref.channels;
    CHECK(consumer.read(stride) == OOA_TRANSPORT_NEED_INPUT);

    const auto deadline = Clock::now() + std::chrono::seconds(10);
    const auto retry = [&] {
        CHECK(Clock::now() < deadline);
        std::this_thread::yield();
    };
    std::atomic<bool> full{};
    std::thread producer([&] {
        for (const auto& unit : units) {
            ooa_transport_sequence result{};
            while (true) {
                const auto status = submit(h, unit, result);
                if (status == OOA_TRANSPORT_OK) break;
                CHECK(status == OOA_TRANSPORT_OUTPUT_FULL && !result.burst_count);
                full.store(true, std::memory_order_release);
                retry();
            }
        }
    });

    // Wait for the first failed push to guarantee a full queue before
    // testing an undersized read and a request spanning two periods.
    while (!full.load(std::memory_order_acquire)) retry();
    CHECK(consumer.read(stride - 1) == OOA_TRANSPORT_INVALID_ARGUMENT);
    const auto crossing = (ref.first_period + 17) * stride;
    CHECK(consumer.read(crossing + 1) == OOA_TRANSPORT_OK && consumer.cursor == crossing);
    constexpr unsigned sizes[]{1, 63, 257, 4095, 11, 1027};
    for (unsigned i = 0;; ++i) {
        const auto status = consumer.read((sizes[i % std::size(sizes)] + 1) * stride - 1);
        if (status == OOA_TRANSPORT_END) break;
        if (status == OOA_TRANSPORT_NEED_INPUT) retry();
        else CHECK(status == OOA_TRANSPORT_OK);
    }
    producer.join();
    CHECK(consumer.cursor == ref.bytes.size());

    // A rejected AU invalidates the rest of a partially read period.
    // Reuse the prepared queue and repeat the first read on the new clock.
    if (format == OOA_TRANSPORT_DTS_CORE) {
        ooa_transport_result result{};
        CHECK(api.reset(h) == OOA_TRANSPORT_OK);
        CHECK(api.push(h, units.front().data(), units.front().size(), &result) == OOA_TRANSPORT_OK);
        consumer.cursor = 0;
        CHECK(consumer.read(stride) == OOA_TRANSPORT_OK);
        CHECK(api.push(h, units[1].data(), 5, &result) == OOA_TRANSPORT_REJECTED);
        CHECK(consumer.read(stride) == OOA_TRANSPORT_INVALID_STATE);
        CHECK(api.reset(h) == OOA_TRANSPORT_OK);
        CHECK(consumer.read(stride) == OOA_TRANSPORT_NEED_INPUT);
    }
    api.destroy(h);
}
} // namespace

int main() {
    CHECK(ooa_transport_get_api(1, 9, sizeof(api), &api) == OOA_TRANSPORT_OK);
    compatible_span();
    multi_capacity();
    Units enhanced;
    std::array<unsigned, 64> flags{};
    for (unsigned i = 0; i < flags.size(); ++i) {
        // Equal-size periods wrap the three slots. Only declaration and
        // payload presence distinguish this sequence of four inputs.
        enhanced.push_back(eac3_fixture::five_channel_frame(i & 1, i & 2));
        if (i & 1) flags[i] = OOA_TRANSPORT_EAC3_TYPE_A;
        if ((i & 3) == 3) flags[i] |= OOA_TRANSPORT_EAC3_JOC_AUX;
    }
    transfer(OOA_TRANSPORT_AC3, std::move(enhanced), flags);
    Units units;
    for (unsigned i = 0; i < 256; ++i) units.push_back(core(512u << (i % 3), i));
    transfer(OOA_TRANSPORT_DTS_CORE, std::move(units));
    Units hd;
    for (unsigned i = 0; i < 64; ++i) {
        const auto samples = 512u << (i % 4);
        auto au = core(samples, i);
        const auto exss = dts_fixture::exss(2, 16, true, false, samples);
        au.insert(au.end(), exss.begin(), exss.end());
        hd.push_back(std::move(au));
    }
    transfer(OOA_TRANSPORT_DTS_HD_2CH, std::move(hd));
    Units mix{{0x40,0x41,0x1b,0xf2,0x2a,0x18,0x03,0x20,0x60,0x73,0x6e}};
    mix.front().resize(26);
    for (unsigned i = 0; i < 64; ++i) {
        Bytes predictive{0x71,0xc4,0x42,0xe8,0x14,0x0b};
        predictive.resize(17, static_cast<std::uint8_t>(i));
        mix.push_back(std::move(predictive));
    }
    transfer(uhd, std::move(mix));
    transfer(OOA_TRANSPORT_TRUEHD_MAT, mat());
    return 0;
}
