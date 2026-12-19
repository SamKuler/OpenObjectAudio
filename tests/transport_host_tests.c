// SPDX-License-Identifier: Apache-2.0
#include <ooa/transport.h>

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);     \
            exit(EXIT_FAILURE);                                                 \
        }                                                                       \
    } while (0)

static ooa_transport_api_v1 api;

static void negotiate(void) {
    /* The prefix and caller-owned bytes are laid out by a 1.0 host. */
    struct {
        struct {
            uint32_t written_size, abi_major, abi_minor;
            ooa_transport_status(OOA_TRANSPORT_CALL* create)(uint32_t, ooa_transport**);
            ooa_transport_status(OOA_TRANSPORT_CALL* push)(ooa_transport*, const uint8_t*, uint32_t,
                                                          ooa_transport_result*);
            ooa_transport_status(OOA_TRANSPORT_CALL* finish)(ooa_transport*, ooa_transport_result*);
            ooa_transport_status(OOA_TRANSPORT_CALL* reset)(ooa_transport*);
            void(OOA_TRANSPORT_CALL* destroy)(ooa_transport*);
        } table;
        uint8_t guard[sizeof(api)];
    } old;
    const uint32_t v10 = sizeof(old.table);
    memset(&old, 0xa5, sizeof(old));
    CHECK(ooa_transport_get_api(2, 0, v10, &old.table) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, OOA_TRANSPORT_ABI_MINOR + 1, sizeof(api), &api) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 0, v10 - 1, &old.table) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 1, v10, &old.table) == OOA_TRANSPORT_ABI_MISMATCH);
    for (size_t i = 0; i < sizeof(old); ++i) CHECK(((unsigned char*)&old)[i] == 0xa5);
    CHECK(ooa_transport_get_api(1, 0, v10, &old.table) == OOA_TRANSPORT_OK);
    CHECK(old.table.written_size == v10 && old.table.abi_major == 1 && old.table.abi_minor == 0);
    for (size_t i = 0; i < sizeof(old.guard); ++i) CHECK(old.guard[i] == 0xa5);
    ooa_transport* handle;
    CHECK(old.table.create(OOA_TRANSPORT_AC3, &handle) == OOA_TRANSPORT_OK);
    old.table.destroy(handle);

    const uint32_t v12 = offsetof(ooa_transport_api_v1, create_dts_uhd);
    memset(&api, 0xa5, sizeof(api));
    const uint32_t v13 = offsetof(ooa_transport_api_v1, create_dts_compatible);
    CHECK(ooa_transport_get_api(1, 4, sizeof(api) - 1, &api) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 3, v13 - 1, &api) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 1, v12 - 1, &api) == OOA_TRANSPORT_ABI_MISMATCH);
    for (size_t i = 0; i < sizeof(api); ++i) CHECK(((unsigned char*)&api)[i] == 0xa5);
    CHECK(ooa_transport_get_api(1, 2, v12, &api) == OOA_TRANSPORT_OK);
    CHECK(api.written_size == v12 && api.abi_minor == 2);
    for (size_t i = v12; i < sizeof(api); ++i) CHECK(((unsigned char*)&api)[i] == 0xa5);
    CHECK(api.create(OOA_TRANSPORT_DTS_HD_2CH, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(handle, 1) == OOA_TRANSPORT_OK);
    api.destroy(handle);
    CHECK(ooa_transport_get_api(1, 3, v13, &api) == OOA_TRANSPORT_OK);
    CHECK(api.abi_minor == 3 && api.written_size == v13 && api.create_dts_uhd && api.push_sequence);
    for (size_t i = v13; i < sizeof(api); ++i) CHECK(((unsigned char*)&api)[i] == 0xa5);
    CHECK(ooa_transport_get_api(1, 2, v10, &old.table) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 1, sizeof(api), &api) == OOA_TRANSPORT_OK);
    CHECK(api.written_size == sizeof(api) && api.abi_minor >= 1);
    CHECK(ooa_transport_get_api(1, 0, sizeof(api), &api) == OOA_TRANSPORT_OK);
    CHECK(api.written_size == sizeof(api) && api.prepare_output && api.read_output);
    CHECK(ooa_transport_get_api(OOA_TRANSPORT_ABI_MAJOR, OOA_TRANSPORT_ABI_MINOR,
                                sizeof(api), &api) == OOA_TRANSPORT_OK);
    CHECK(api.written_size == sizeof(api) && api.abi_major == 1 && api.abi_minor == OOA_TRANSPORT_ABI_MINOR);
}

static void no_output(ooa_transport* handle, uint32_t capacity, ooa_transport_status status) {
    uint8_t bytes[16];
    ooa_transport_delivery d;
    CHECK(capacity <= sizeof(bytes));
    memset(bytes, 0xa5, sizeof(bytes));
    memset(&d, 0xa5, sizeof(d));
    CHECK(api.read_output(handle, bytes, capacity, &d) == status);
    CHECK(!d.first_carrier_frame && !d.carrier_rate_hz && !d.carrier_channels && !d.carrier_frames && !d.byte_count);
    for (size_t i = 0; i < sizeof(bytes); ++i) CHECK(bytes[i] == 0xa5);
}

static void read_frames(ooa_transport* handle, uint32_t capacity, uint64_t start, uint32_t frames,
                        uint32_t rate, uint32_t channels, const uint8_t* expected) {
    static uint8_t bytes[2 * 61440 + 1];
    ooa_transport_delivery d;
    CHECK(capacity < sizeof(bytes));
    memset(bytes, 0xa5, capacity + 1);
    CHECK(api.read_output(handle, bytes, capacity, &d) == OOA_TRANSPORT_OK);
    CHECK(d.first_carrier_frame == start && d.carrier_frames == frames);
    CHECK(d.carrier_rate_hz == rate && d.carrier_channels == channels);
    CHECK(d.byte_count == frames * channels * 2 && d.byte_count <= capacity);
    CHECK(memcmp(bytes, expected, d.byte_count) == 0);
    for (uint32_t i = d.byte_count; i <= capacity; ++i) CHECK(bytes[i] == 0xa5);
}

static unsigned word(const uint8_t* p) {
    return p[0] | ((unsigned)p[1] << 8);
}

static void carrier(const ooa_transport_burst* b, unsigned rate, unsigned channels,
                    unsigned frames, unsigned pc, unsigned pd) {
    CHECK(b->carrier_rate_hz == rate && b->carrier_channels == channels && b->carrier_frames == frames);
    CHECK(b->bytes && b->byte_count == 2 * channels * frames);
    CHECK(word(b->bytes) == 0xf872 && word(b->bytes + 2) == 0x4e1f);
    CHECK(b->pc == pc && word(b->bytes + 4) == pc);
    CHECK(b->pd == pd && word(b->bytes + 6) == pd);
}

static void payload(const ooa_transport_burst* b, unsigned offset, const uint8_t* input, unsigned length) {
    CHECK(offset + length <= b->byte_count);
    for (unsigned i = 0; i < length; ++i) CHECK(b->bytes[offset + (i ^ 1u)] == input[i]);
}

static void ac3(const char* path, int enhanced) {
    uint8_t au[4096];
    FILE* file = fopen(path, "rb");
    CHECK(file);
    uint32_t size = (uint32_t)fread(au, 1, sizeof(au), file);
    CHECK(size > 1 && feof(file) && !ferror(file) && fclose(file) == 0);
    ooa_transport* handle;
    ooa_transport_result result;
    CHECK(api.create(OOA_TRANSPORT_AC3, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(handle, 2) == OOA_TRANSPORT_OK);
    no_output(handle, 16, OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.push(handle, au, size, &result) == OOA_TRANSPORT_OK);
    CHECK(result.burst_count == 1 && !result.error);
    const ooa_transport_burst* b = &result.bursts[0];
    if (enhanced) carrier(b, 192000, 2, 6144, 21, size);
    else carrier(b, 48000, 2, 1536, 1, size * 8);
    payload(b, 8, au, size);
    for (unsigned i = 8 + size; i < b->byte_count; ++i) CHECK(b->bytes[i] == 0);

    read_frames(handle, 15, 0, 3, b->carrier_rate_hz, 2, b->bytes);
    CHECK(api.push(handle, au, size - 1, &result) == OOA_TRANSPORT_REJECTED);
    CHECK(!result.burst_count && !result.bursts[0].bytes && result.error && result.error_offset == size);
    no_output(handle, 16, OOA_TRANSPORT_INVALID_STATE);
    CHECK(api.push(handle, au, size, &result) == OOA_TRANSPORT_INVALID_STATE);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    no_output(handle, 16, OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.push(handle, au, size, &result) == OOA_TRANSPORT_OK && result.burst_count == 1);
    read_frames(handle, b->byte_count + 4, 0, b->carrier_frames, b->carrier_rate_hz, 2, b->bytes);
    CHECK(api.finish(handle, &result) == OOA_TRANSPORT_OK && !result.burst_count);
    no_output(handle, 16, OOA_TRANSPORT_END);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(handle, 0) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, au, size, &result) == OOA_TRANSPORT_OK && result.burst_count == 1);
    no_output(handle, 16, OOA_TRANSPORT_INVALID_STATE);
    api.destroy(handle);
}

static void eac3_stream(void) {
    /* Same 48 kHz mono programme, six blocks as one frame or as two
       three-block frames with convsync on the first frame. */
    uint8_t single[64] = {0x0b, 0x77, 0, 0x1f, 0x32, 0x80};
    uint8_t pair[128] = {0x0b, 0x77, 0, 0x1f, 0x22, 0x80, 0x04};
    memcpy(pair + 64, pair, 6);
    ooa_transport* handle;
    ooa_transport_result r;
    CHECK(api.create(OOA_TRANSPORT_AC3, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, single, sizeof(single), &r) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, pair, sizeof(pair), &r) == OOA_TRANSPORT_REJECTED);
    CHECK(!r.burst_count && r.error && r.error_offset == sizeof(single));
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, pair, sizeof(pair), &r) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, pair, sizeof(pair), &r) == OOA_TRANSPORT_OK);
    pair[4] = pair[68] = 0x62; /* 44.1 kHz */
    CHECK(api.push(handle, pair, sizeof(pair), &r) == OOA_TRANSPORT_REJECTED);
    CHECK(!r.burst_count && r.error && r.error_offset == 2 * sizeof(pair));
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, pair, sizeof(pair), &r) == OOA_TRANSPORT_OK && r.burst_count == 1);
    carrier(&r.bursts[0], 176400, 2, 6144, 21, sizeof(pair));
    api.destroy(handle);
}

static void dts(void) {
    /* Synthetic 512-sample core and 64-byte ExSS 0 from dts_hd_burst_tests.cpp. */
    uint8_t au[1024 + 64] = {0x7f, 0xfe, 0x80, 0x01, 0xfc, 0x3c, 0x3f, 0xf0, 0xb5, 0xe0, 1, 0x38, 0, 3};
    const uint8_t exss[] = {
        0x64, 0x58, 0x20, 0x25, 0, 3, 0x60, 7, 0xf8, 0, 0x80, 0x80, 8, 0xc1,
        0x40, 0x5f, 0, 0x70, 0x80, 0x10, 8, 1, 0x18, 0, 0, 0, 0xe0, 0x2f};
    memcpy(au + 1024, exss, sizeof(exss));
    ooa_transport *core, *hd;
    ooa_transport_result first, second;
    CHECK(api.create(OOA_TRANSPORT_DTS_CORE, &core) == OOA_TRANSPORT_OK);
    CHECK(api.create(OOA_TRANSPORT_DTS_HD, &hd) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(core, 1) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(hd, 1) == OOA_TRANSPORT_OK);
    CHECK(api.push(core, au, 1024, &first) == OOA_TRANSPORT_OK && first.burst_count == 1);
    CHECK(api.push(hd, au, sizeof(au), &second) == OOA_TRANSPORT_OK && second.burst_count == 1);
    carrier(&first.bursts[0], 48000, 2, 512, 11, 8192);
    payload(&first.bursts[0], 8, au, 1024);
    carrier(&second.bursts[0], 192000, 8, 2048, 0x0411, 0x0458);
    payload(&second.bursts[0], 20, au, sizeof(au));
    no_output(hd, 15, OOA_TRANSPORT_INVALID_ARGUMENT);
    read_frames(hd, 32768, 0, 2048, 192000, 8, second.bursts[0].bytes);
    CHECK(api.push(hd, au, 1024, &second) == OOA_TRANSPORT_REJECTED);
    CHECK(second.error && second.error_offset == sizeof(au) + 1024 && !second.burst_count);

    ooa_transport* pair;
    CHECK(api.create(OOA_TRANSPORT_DTS_HD_2CH, &pair) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(pair, 1) == OOA_TRANSPORT_OK);
    CHECK(api.push(pair, au, sizeof(au), &second) == OOA_TRANSPORT_OK && second.burst_count == 1);
    carrier(&second.bursts[0], 192000, 2, 2048, 0x0211, 0x0458);
    payload(&second.bursts[0], 20, au, sizeof(au));
    read_frames(pair, 8192, 0, 2048, 192000, 2, second.bursts[0].bytes);
    CHECK(api.reset(pair) == OOA_TRANSPORT_OK);
    CHECK(api.push(pair, au, sizeof(au), &second) == OOA_TRANSPORT_OK);
    read_frames(pair, 7, 0, 1, 192000, 2, second.bursts[0].bytes);
    api.destroy(pair);

    /* Even one unread frame occupies the slot. Retry a different period
       size and check both the carrier clock and the input byte offset. */
    uint8_t saved[2048];
    memcpy(saved, first.bursts[0].bytes, sizeof(saved));
    read_frames(core, 2047, 0, 511, 48000, 2, saved);
    au[5] = 0x7c; /* 32 blocks */
    CHECK(api.push(core, au, 1024, &first) == OOA_TRANSPORT_OUTPUT_FULL);
    CHECK(!first.burst_count && !first.bursts[0].bytes && !first.error);
    read_frames(core, 8, 511, 1, 48000, 2, saved + 2044);
    CHECK(api.push(core, au, 1024, &first) == OOA_TRANSPORT_OK && first.burst_count == 1);
    carrier(&first.bursts[0], 48000, 2, 1024, 12, 8192);
    payload(&first.bursts[0], 8, au, 1024);
    read_frames(core, 4096, 512, 1024, 48000, 2, first.bursts[0].bytes);
    au[5] = 0x3c;
    au[8] = 0xa1; /* 44.1 kHz core */
    CHECK(api.push(core, au, 1024, &first) == OOA_TRANSPORT_REJECTED && first.error_offset == 2048);
    CHECK(api.reset(core) == OOA_TRANSPORT_OK);
    CHECK(api.push(core, au, 1024, &first) == OOA_TRANSPORT_OK && first.burst_count == 1);
    carrier(&first.bursts[0], 44100, 2, 512, 11, 8192);
    memcpy(saved, first.bursts[0].bytes, sizeof(saved));
    CHECK(api.finish(core, &first) == OOA_TRANSPORT_OK && !first.burst_count);
    read_frames(core, 2048, 0, 512, 44100, 2, saved);
    no_output(core, 4, OOA_TRANSPORT_END);
    api.destroy(core);
    api.destroy(hd);
}

static void mat(void) {
    /* truehd_mat_tests.cpp: a major sync and a late AU spanning two periods. */
    const uint8_t major[] = {
        0x80, 0x1b, 0xff, 0xd8, 0xf8, 0x72, 0x6f, 0xba, 0, 7, 0x80, 0x0f, 0xb7, 0x52, 0, 0,
        0, 0, 0x8c, 0x7f, 0x10, 0x14, 0, 0, 0, 0, 0, 0, 0, 0, 0x4c, 0xa0, 0x20, 0x0a,
        0xf1, 0xea, 0, 0, 1, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0xd2, 0x80, 0xf3, 0xd8};
    uint8_t late[300] = {0xb0, 0x96, 7, 0x57, 0x40, 0x93};
    for (unsigned i = 6; i < sizeof(late); ++i) late[i] = (uint8_t)(i + 1879);
    ooa_transport* handle;
    ooa_transport_result r;
    enum { period = 61440 };
    static uint8_t expected[3 * period];
    CHECK(api.create(OOA_TRANSPORT_TRUEHD_MAT, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, major, sizeof(major), &r) == OOA_TRANSPORT_OK && !r.burst_count);
    CHECK(api.push(handle, late, 0, &r) == OOA_TRANSPORT_INVALID_ARGUMENT);
    CHECK(api.push(handle, late, sizeof(late), &r) == OOA_TRANSPORT_OK && r.burst_count == 2);
    for (unsigned i = 0; i < 2; ++i) {
        carrier(&r.bursts[i], 192000, 8, 3840, 0x16, 61424);
        memcpy(expected + i * period, r.bursts[i].bytes, period);
    }
    payload(&r.bursts[0], 28, major, sizeof(major));
    payload(&r.bursts[1], 61384, late, 32);
    CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK && r.burst_count == 1);
    carrier(&r.bursts[0], 192000, 8, 3840, 0x16, 61424);
    payload(&r.bursts[0], 28, late + 32, sizeof(late) - 32);
    memcpy(expected + 2 * period, r.bursts[0].bytes, period);
    CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK && !r.burst_count && !r.bursts[0].bytes);
    CHECK(api.push(handle, major, sizeof(major), &r) == OOA_TRANSPORT_INVALID_STATE);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, major, sizeof(major), &r) == OOA_TRANSPORT_OK && !r.burst_count);
    CHECK(api.push(handle, late, sizeof(late) - 1, &r) == OOA_TRANSPORT_REJECTED);
    CHECK(r.error && r.error_offset == sizeof(major) && !r.burst_count);
    CHECK(api.finish(handle, &r) == OOA_TRANSPORT_INVALID_STATE && !r.burst_count);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, major, sizeof(major), &r) == OOA_TRANSPORT_OK && !r.burst_count);
    CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK && r.burst_count == 1);
    payload(&r.bursts[0], 28, major, sizeof(major));

    /* Queue the same stream. A partial read cannot make room for the
       pending tail. Crossing the period boundary frees one slot, enough
       for finish but not for another AU. */
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(handle, 1) == OOA_TRANSPORT_INVALID_ARGUMENT);
    CHECK(api.prepare_output(handle, 2) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, major, sizeof(major), &r) == OOA_TRANSPORT_OK && !r.burst_count);
    CHECK(api.prepare_output(handle, 0) == OOA_TRANSPORT_INVALID_STATE);
    no_output(handle, 16, OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.push(handle, late, sizeof(late), &r) == OOA_TRANSPORT_OK && r.burst_count == 2);
    for (unsigned i = 0; i < 2; ++i) {
        carrier(&r.bursts[i], 192000, 8, 3840, 0x16, 61424);
        CHECK(memcmp(r.bursts[i].bytes, expected + i * period, period) == 0);
    }
    read_frames(handle, period - 1, 0, 3839, 192000, 8, expected);
    CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OUTPUT_FULL);
    CHECK(!r.burst_count && !r.bursts[0].bytes && !r.bursts[1].bytes && !r.error);
    read_frames(handle, 32, 3839, 2, 192000, 8, expected + period - 16);
    const uint8_t next[18] = {0xb0, 9, 7, 0x7f, 0x40, 6}; /* input_timing = 1919 */
    CHECK(api.push(handle, next, sizeof(next), &r) == OOA_TRANSPORT_OUTPUT_FULL);
    CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK && r.burst_count == 1);
    carrier(&r.bursts[0], 192000, 8, 3840, 0x16, 61424);
    CHECK(memcmp(r.bursts[0].bytes, expected + 2 * period, period) == 0);
    CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK && !r.burst_count);
    read_frames(handle, 2 * period, 3841, 7679, 192000, 8, expected + period + 16);
    no_output(handle, 16, OOA_TRANSPORT_END);

    /* Same arrival clock, but this AU ends exactly at the trailer.
       Even with both slots full, finish needs no additional period. */
    const uint8_t exact[32] = {0x20, 0x10, 7, 0x57, 0x40, 0x0d};
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, major, sizeof(major), &r) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, exact, sizeof(exact), &r) == OOA_TRANSPORT_OK && r.burst_count == 2);
    memcpy(expected + period, r.bursts[1].bytes, period);
    CHECK(api.finish(handle, &r) == OOA_TRANSPORT_OK && !r.burst_count);
    read_frames(handle, 2 * period, 0, 7680, 192000, 8, expected);
    no_output(handle, 16, OOA_TRANSPORT_END);
    api.destroy(handle);
}

static void uhd(void) {
    uint8_t sync[26] = {0x40,0x41,0x1b,0xf2,0x2a,0x18,0x03,0x20,0x60,0x73,0x6e};
    const uint8_t next[17] = {0x71,0xc4,0x42,0xe8,0x14,0x0b};
    for (unsigned i = 11; i < sizeof(sync); ++i) sync[i] = (uint8_t)i;
    ooa_transport* handle;
    ooa_transport_result old;
    ooa_transport_sequence result;
    CHECK(api.create_dts_uhd(4, 8, 1, &handle) == OOA_TRANSPORT_INVALID_ARGUMENT && !handle);
    CHECK(api.create_dts_uhd(8, 16, 1, &handle) == OOA_TRANSPORT_INVALID_ARGUMENT && !handle);
    CHECK(api.create_dts_uhd(8, 8, 3, &handle) == OOA_TRANSPORT_INVALID_ARGUMENT && !handle);
    CHECK(api.create_dts_uhd(8, 8, 4, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(handle, 7) == OOA_TRANSPORT_INVALID_ARGUMENT);
    CHECK(api.prepare_output(handle, 8) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, sync, sizeof(sync), &old) == OOA_TRANSPORT_INVALID_ARGUMENT && !old.burst_count);
    CHECK(api.push_sequence(handle, sync, sizeof(sync), &result) == OOA_TRANSPORT_OK);
    CHECK(result.burst_count == 8);
    static uint8_t wire[65536];
    unsigned cursor = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const ooa_transport_burst* b = &result.bursts[i];
        const unsigned n = i < 2 ? 4 : 3;
        carrier(b, 192000, 8, 512, 0x0a11, 1 + n);
        CHECK(b->bytes[9] == (0x61 | (i << 2)));
        for (unsigned j = 1; j <= n; ++j) CHECK(b->bytes[8 + (j ^ 1)] == sync[cursor++]);
        memcpy(wire + 8192 * i, b->bytes, 8192);
    }
    CHECK(cursor == sizeof(sync));
    read_frames(handle, sizeof(wire) - 16, 0, 4095, 192000, 8, wire);
    CHECK(api.push_sequence(handle, next, sizeof(next), &result) == OOA_TRANSPORT_OUTPUT_FULL);
    CHECK(!result.burst_count && !result.error);
    read_frames(handle, 16, 4095, 1, 192000, 8, wire + sizeof(wire) - 16);
    CHECK(api.push_sequence(handle, next, sizeof(next), &result) == OOA_TRANSPORT_OK && result.burst_count == 8);
    CHECK(api.finish(handle, &old) == OOA_TRANSPORT_OK && !old.burst_count);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    no_output(handle, 16, OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.push_sequence(handle, next, sizeof(next), &result) == OOA_TRANSPORT_REJECTED);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.finish(handle, &old) == OOA_TRANSPORT_REJECTED);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    uint8_t combined[sizeof(sync) + sizeof(next)];
    memcpy(combined, sync, sizeof(sync));
    memcpy(combined + sizeof(sync), next, sizeof(next));
    CHECK(api.push_sequence(handle, combined, sizeof(combined), &result) == OOA_TRANSPORT_REJECTED);
    CHECK(result.error_offset == sizeof(sync) && !result.burst_count);
    api.destroy(handle);
}

static uint8_t* load(const char* path, uint32_t* size) {
    FILE* file = fopen(path, "rb");
    CHECK(file && fseek(file, 0, SEEK_END) == 0);
    const long length = ftell(file);
    CHECK(length >= 0 && length < (1l << 24) && fseek(file, 0, SEEK_SET) == 0);
    uint8_t* bytes = malloc((size_t)length + 1);
    CHECK(bytes && fread(bytes, 1, (size_t)length, file) == (size_t)length);
    fclose(file);
    *size = (uint32_t)length;
    return bytes;
}

/* dts-compatible P SEGMENT [-- SEGMENT ...]. A segment is the expected
 * carrier file, the rejected call and its offset, then one file per AU.
 * The call is - for none, or the zero-based AU index, where the AU count
 * names finish. Bursts before a rejection must match the carrier file.
 * One handle serves every segment, with reset in between, so each later
 * segment also checks recovery. */
static int dts_compatible_files(int argc, char** argv) {
    CHECK(argc >= 4);
    ooa_transport* handle;
    CHECK(api.create_dts_compatible((uint32_t)strtoul(argv[2], NULL, 10), &handle) == OOA_TRANSPORT_OK);
    for (int i = 3; i < argc; ++i) {
        CHECK(i + 2 < argc);
        uint32_t reference_size, cursor = 0;
        uint8_t* reference = load(argv[i++], &reference_size);
        const int fails = strcmp(argv[i], "-") != 0;
        const unsigned long index = fails ? strtoul(argv[i], NULL, 10) : (unsigned long)-1;
        const unsigned long long offset = strtoull(argv[++i], NULL, 10);
        ++i;
        ooa_transport_result r;
        unsigned long count = 0;
        int rejected = 0;
        for (; i < argc && strcmp(argv[i], "--"); ++i, ++count) {
            if (rejected) continue;
            uint32_t size;
            uint8_t* au = load(argv[i], &size);
            const ooa_transport_status status = api.push(handle, au, size, &r);
            free(au);
            if (count == index) {
                CHECK(status == OOA_TRANSPORT_REJECTED && !r.burst_count && r.error && *r.error);
                CHECK(r.error_offset == offset);
                rejected = 1;
                continue;
            }
            CHECK(status == OOA_TRANSPORT_OK && r.burst_count <= 1);
            for (uint32_t j = 0; j < r.burst_count; ++j) {
                const ooa_transport_burst* b = &r.bursts[j];
                CHECK(b->carrier_channels == 2 && b->byte_count <= reference_size - cursor);
                CHECK(memcmp(b->bytes, reference + cursor, b->byte_count) == 0);
                cursor += b->byte_count;
            }
        }
        if (!rejected) {
            const ooa_transport_status status = api.finish(handle, &r);
            CHECK(!r.burst_count);
            if (count == index) CHECK(status == OOA_TRANSPORT_REJECTED && r.error && r.error_offset == offset);
            else CHECK(status == OOA_TRANSPORT_OK && !fails);
        }
        CHECK(cursor == reference_size);
        free(reference);
        CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    }
    api.destroy(handle);
    return 0;
}

int main(int argc, char** argv) {
    if (argc > 1 && !strcmp(argv[1], "dts-compatible")) {
        CHECK(ooa_transport_get_api(OOA_TRANSPORT_ABI_MAJOR, 4, sizeof(api), &api) == OOA_TRANSPORT_OK);
        return dts_compatible_files(argc, argv);
    }
    CHECK(argc == 3);
    negotiate();
    ooa_transport* invalid;
    CHECK(api.create(0, &invalid) == OOA_TRANSPORT_INVALID_ARGUMENT && !invalid);
    CHECK(api.create_dts_compatible(8, &invalid) == OOA_TRANSPORT_INVALID_ARGUMENT && !invalid);
    ac3(argv[1], 0);
    ac3(argv[2], 1);
    eac3_stream();
    dts();
    uhd();
    mat();
    return 0;
}
