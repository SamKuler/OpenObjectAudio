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
    const uint32_t v13 = offsetof(ooa_transport_api_v1, create_dts_compatible);
    const uint32_t v14 = offsetof(ooa_transport_api_v1, create_dts_uhd_fefe);
    const uint32_t v15 = offsetof(ooa_transport_api_v1, create_dts_receiver);
    const uint32_t v16 = offsetof(ooa_transport_api_v1, receive_dts_sync);
    const uint32_t v17 = offsetof(ooa_transport_api_v1, receive_dts_timed);
    const uint32_t v18 = offsetof(ooa_transport_api_v1, peek_output_info);
    const uint32_t v19 = offsetof(ooa_transport_api_v1, create_period_receiver);
    memset(&api, 0xa5, sizeof(api));
    CHECK(ooa_transport_get_api(1, 10, sizeof(api) - 1, &api) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 9, v19 - 1, &api) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 8, v18 - 1, &api) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 7, v17 - 1, &api) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 6, v16 - 1, &api) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 5, v15 - 1, &api) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 4, v14 - 1, &api) == OOA_TRANSPORT_ABI_MISMATCH);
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
    CHECK(ooa_transport_get_api(1, 4, v14, &api) == OOA_TRANSPORT_OK);
    CHECK(api.abi_minor == 4 && api.written_size == v14 && api.create_dts_compatible);
    for (size_t i = v14; i < sizeof(api); ++i) CHECK(((unsigned char*)&api)[i] == 0xa5);
    CHECK(api.create_dts_compatible(0, &handle) == OOA_TRANSPORT_OK);
    api.destroy(handle);
    CHECK(ooa_transport_get_api(1, 5, v15, &api) == OOA_TRANSPORT_OK);
    CHECK(api.abi_minor == 5 && api.written_size == v15 && api.create_dts_uhd_fefe && api.peek_output);
    for (size_t i = v15; i < sizeof(api); ++i) CHECK(((unsigned char*)&api)[i] == 0xa5);
    CHECK(api.create_dts_uhd_fefe(2, 1, 1, &handle) == OOA_TRANSPORT_OK);
    api.destroy(handle);
    /* A partial receiver table must still negotiate down to the complete 1.5 prefix. */
    CHECK(ooa_transport_get_api(1, 5, v16 - 1, &api) == OOA_TRANSPORT_OK);
    CHECK(api.abi_minor == 5 && api.written_size == v15);
    for (size_t i = v15; i < sizeof(api); ++i) CHECK(((unsigned char*)&api)[i] == 0xa5);
    CHECK(ooa_transport_get_api(1, 6, v16, &api) == OOA_TRANSPORT_OK);
    CHECK(api.abi_minor == 6 && api.written_size == v16 && api.receive_dts && api.destroy_receiver);
    for (size_t i = v16; i < sizeof(api); ++i) CHECK(((unsigned char*)&api)[i] == 0xa5);
    CHECK(ooa_transport_get_api(1, 7, v17, &api) == OOA_TRANSPORT_OK);
    CHECK(api.abi_minor == 7 && api.written_size == v17 && api.receive_dts_sync);
    for (size_t i = v17; i < sizeof(api); ++i) CHECK(((unsigned char*)&api)[i] == 0xa5);
    CHECK(ooa_transport_get_api(1, 8, v18, &api) == OOA_TRANSPORT_OK);
    CHECK(api.abi_minor == 8 && api.written_size == v18 && api.receive_dts_timed);
    for (size_t i = v18; i < sizeof(api); ++i) CHECK(((unsigned char*)&api)[i] == 0xa5);
    CHECK(ooa_transport_get_api(1, 9, sizeof(api) - 1, &api) == OOA_TRANSPORT_OK);
    CHECK(api.abi_minor == 9 && api.written_size == v19 && api.peek_output_info);
    for (size_t i = v19; i < sizeof(api); ++i) CHECK(((unsigned char*)&api)[i] == 0xa5);
    CHECK(ooa_transport_get_api(1, 2, v10, &old.table) == OOA_TRANSPORT_ABI_MISMATCH);
    CHECK(ooa_transport_get_api(1, 1, sizeof(api), &api) == OOA_TRANSPORT_OK);
    CHECK(api.written_size == sizeof(api) && api.abi_minor >= 1);
    CHECK(ooa_transport_get_api(1, 0, sizeof(api), &api) == OOA_TRANSPORT_OK);
    CHECK(api.written_size == sizeof(api) && api.prepare_output && api.read_output);
    CHECK(ooa_transport_get_api(OOA_TRANSPORT_ABI_MAJOR, OOA_TRANSPORT_ABI_MINOR,
                                sizeof(api), &api) == OOA_TRANSPORT_OK);
    CHECK(api.written_size == sizeof(api) && api.abi_major == 1 && api.abi_minor == OOA_TRANSPORT_ABI_MINOR);
    CHECK(api.create_dts_receiver && api.receive_dts && api.reset_receiver && api.destroy_receiver);
    CHECK(api.receive_dts_sync && api.receive_dts_timed && api.peek_output_info);
    CHECK(api.create_period_receiver && api.receive_period && api.receive_period_sync && api.receive_period_timed);
}

static void no_output(ooa_transport* handle, uint32_t capacity, ooa_transport_status status) {
    uint8_t bytes[16];
    ooa_transport_delivery d;
    if (status != OOA_TRANSPORT_INVALID_ARGUMENT) {
        ooa_transport_period_info info;
        memset(&info, 0xa5, sizeof(info));
        CHECK(api.peek_output_info(handle, &info) == status && !info.flags && !info.period.carrier_frames);
        CHECK(!info.eac3_channel_map);
    }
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

static void received_ac3(const ooa_transport_burst* b, const uint8_t* au, uint32_t size,
                         const ooa_transport_period_info* sent) {
    ooa_transport_receiver* input = NULL;
    ooa_transport_received_period period;
    CHECK(api.create_period_receiver(b->pc & 31, &input) == OOA_TRANSPORT_OK);
    uint8_t header[8];
    memcpy(header, b->bytes, sizeof(header));
    header[6] = 0xf8;
    header[7] = 0xff;
    CHECK(api.receive_period(input, header, sizeof(header), &period) == OOA_TRANSPORT_REJECTED);
    CHECK(period.consumed_bytes == sizeof(header) && !period.byte_offset);
    CHECK(api.reset_receiver(input) == OOA_TRANSPORT_OK);
    CHECK(api.receive_period(input, b->bytes, 3, &period) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(period.consumed_bytes == 3 && period.bytes == NULL);
    CHECK(api.receive_period_sync(input, b->bytes, 5, &period) == OOA_TRANSPORT_INVALID_STATE);
    CHECK(!period.consumed_bytes);
    ooa_transport_access_unit dts;
    CHECK(api.receive_dts(input, b->bytes, 5, &dts) == OOA_TRANSPORT_INVALID_STATE);
    CHECK(api.receive_period(input, b->bytes + 3, b->byte_count - 3, &period) == OOA_TRANSPORT_OK);
    CHECK(period.consumed_bytes == b->byte_count - 3 && period.access_units == 1);
    CHECK(period.byte_count == size && memcmp(au, period.bytes, size) == 0);
    CHECK(period.info.period.pc == b->pc && period.info.period.pd == b->pd);
    CHECK(period.info.period.source_channels == sent->period.source_channels);
    CHECK(period.info.period.source_rate_hz == sent->period.source_rate_hz);
    CHECK(period.info.eac3_channel_map == sent->eac3_channel_map && period.info.flags == sent->flags);
    CHECK(!period.info.period.first_carrier_frame && period.info.period.carrier_frames == b->carrier_frames);

    CHECK(api.reset_receiver(input) == OOA_TRANSPORT_OK);
    ooa_transport_delivery block = {9000, b->carrier_rate_hz, 2, b->carrier_frames, b->byte_count};
    CHECK(api.receive_period_timed(input, b->bytes, &block, &period) == OOA_TRANSPORT_OK);
    CHECK(period.capture_first_carrier_frame == 9000 && !period.missing_carrier_frames);
    CHECK(api.receive_period_timed(input, b->bytes, &block, &period) == OOA_TRANSPORT_INVALID_ARGUMENT);
    CHECK(!period.consumed_bytes);
    /* A timestamp gap must not erase the preceding complete STOP. */
    const uint8_t stop[16] = {0x72, 0xf8, 0x1f, 0x4e, 3, 1, 32, 0, 33};
    const uint32_t pause = b->pc == 21 ? 4 : 3;
    ooa_transport_delivery s = {9000 + b->carrier_frames, b->carrier_rate_hz, 2, pause, 4 * pause};
    CHECK(api.receive_period_timed(input, stop, &s, &period) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(period.consumed_bytes == s.byte_count);
    block.first_carrier_frame += pause;
    block.first_carrier_frame += b->carrier_frames + 19;
    CHECK(api.receive_period_timed(input, b->bytes, &block, &period) == OOA_TRANSPORT_OK);
    CHECK(period.segment_index == 1 && !period.info.period.first_carrier_frame);
    CHECK(period.capture_first_carrier_frame == block.first_carrier_frame && period.missing_carrier_frames == 19);
    CHECK(period.byte_offset == b->byte_count + s.byte_count && !period.discarded_bytes);
    CHECK(period.pause_carrier_frames == pause && period.stop && period.first_gap_samples == 33);
    CHECK(api.receive_period_timed(input, NULL, NULL, &period) == OOA_TRANSPORT_END);
    api.destroy_receiver(input);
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
    /* c_api_room.ec3 carries OAMD and JOC but omits the Type A declaration. */
    ooa_transport_period_info info;
    CHECK(api.peek_output_info(handle, &info) == OOA_TRANSPORT_OK && !info.flags);
    CHECK(info.eac3_channel_map == (enhanced ? 0xf800 : 0));
    received_ac3(b, au, size, &info);
    CHECK(info.period.first_carrier_frame == 3 && info.period.carrier_frames == b->carrier_frames);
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

static void peek_periods(void) {
    uint8_t au[64] = {0x0b, 0x77, 0, 0x1f, 0x32, 0x80};
    ooa_transport* handle;
    ooa_transport_result result;
    ooa_transport_period p;
    CHECK(api.create(OOA_TRANSPORT_AC3, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.peek_output(handle, &p) == OOA_TRANSPORT_INVALID_STATE);
    CHECK(api.prepare_output(handle, 2) == OOA_TRANSPORT_OK);
    CHECK(api.peek_output(handle, &p) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.push(handle, au, sizeof(au), &result) == OOA_TRANSPORT_OK);
    au[4] = 0x34; /* Next period is stereo with the same carrier clock. */
    CHECK(api.push(handle, au, sizeof(au), &result) == OOA_TRANSPORT_OK);
    CHECK(api.finish(handle, &result) == OOA_TRANSPORT_OK);
    uint8_t bytes[6144 * 4];
    ooa_transport_delivery d;
    for (unsigned ch = 1; ch <= 2; ++ch) {
        CHECK(api.peek_output(handle, &p) == OOA_TRANSPORT_OK);
        CHECK(p.source_channels == ch && p.source_rate_hz == 48000);
        CHECK(p.first_carrier_frame == (ch - 1) * 6144 && p.carrier_frames == 6144);
        CHECK(p.carrier_rate_hz == 192000 && p.carrier_channels == 2 && p.pc == 21 && p.pd == sizeof(au));
        CHECK(api.read_output(handle, bytes, 4, &d) == OOA_TRANSPORT_OK);
        CHECK(d.first_carrier_frame == p.first_carrier_frame && word(bytes) == 0xf872);
        CHECK(api.peek_output(handle, &p) == OOA_TRANSPORT_OK);
        CHECK(p.first_carrier_frame == d.first_carrier_frame + 1 && p.carrier_frames == 6144 && p.source_channels == ch);
        CHECK(api.read_output(handle, bytes, sizeof(bytes) - 4, &d) == OOA_TRANSPORT_OK && d.carrier_frames == 6143);
    }
    CHECK(api.peek_output(handle, &p) == OOA_TRANSPORT_END && !p.carrier_frames);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.peek_output(handle, &p) == OOA_TRANSPORT_NEED_INPUT);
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

static void eac3_dependent_queue(void) {
    /* Two groups at 32 kHz. A three-block 5.1 primary and a stereo
       dependent vary in byte length between groups. */
    uint8_t au[256] = {
        0x0b, 0x77, 0, 0x1f, 0xaf, 0x80, 0x04,
        [64] = 0x0b, 0x77, 0x40, 0x1f, 0xa4, 0x80, 0x10, 0x20, /* Lrs/Rrs */
        [128] = 0x0b, 0x77, 0, 0x20, 0xaf, 0x80,
        [194] = 0x0b, 0x77, 0x40, 0x1e, 0xa4, 0x80, 0x10, 0x20
    };
    ooa_transport* h;
    ooa_transport_result r;
    ooa_transport_period p;
    ooa_transport_delivery d;
    uint8_t bytes[6144 * 4];
    CHECK(api.create(OOA_TRANSPORT_AC3, &h) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(h, 1) == OOA_TRANSPORT_OK);
    CHECK(api.push(h, au, sizeof(au), &r) == OOA_TRANSPORT_OK);
    carrier(&r.bursts[0], 128000, 2, 6144, 21, sizeof(au));
    payload(&r.bursts[0], 8, au, sizeof(au));
    CHECK(api.read_output(h, bytes, 4, &d) == OOA_TRANSPORT_OK);

    /* The next period replaces Ls/Rs. Back-pressure keeps the old
       programme and its clock visible until the last frame is read. */
    au[70] = au[200] = 0x11;
    au[71] = au[201] = 0x80;
    CHECK(api.push(h, au, sizeof(au), &r) == OOA_TRANSPORT_OUTPUT_FULL);
    CHECK(api.peek_output(h, &p) == OOA_TRANSPORT_OK);
    ooa_transport_period_info info;
    CHECK(api.peek_output_info(h, &info) == OOA_TRANSPORT_OK && info.eac3_channel_map == 0xfa01);
    CHECK(p.source_rate_hz == 32000 && p.source_channels == 8 && p.first_carrier_frame == 1);
    CHECK(api.read_output(h, bytes, sizeof(bytes), &d) == OOA_TRANSPORT_OK && d.carrier_frames == 6143);
    CHECK(api.push(h, au, sizeof(au), &r) == OOA_TRANSPORT_OK);
    CHECK(api.peek_output(h, &p) == OOA_TRANSPORT_OK && p.first_carrier_frame == 6144 && p.source_channels == 6);
    CHECK(api.peek_output_info(h, &info) == OOA_TRANSPORT_OK && info.eac3_channel_map == 0xf801);

    CHECK(api.reset(h) == OOA_TRANSPORT_OK);
    au[200] = 0x10;
    au[201] = 0x20; /* Different maps in one AU. */
    CHECK(api.push(h, au, sizeof(au), &r) == OOA_TRANSPORT_OK);
    CHECK(api.peek_output(h, &p) == OOA_TRANSPORT_OK && !p.first_carrier_frame && !p.source_channels);
    CHECK(api.peek_output_info(h, &info) == OOA_TRANSPORT_OK && !info.eac3_channel_map);
    CHECK(api.read_output(h, bytes, sizeof(bytes), &d) == OOA_TRANSPORT_OK);
    au[201] = 0x00; /* Empty explicit map cannot describe two coded channels. */
    CHECK(api.push(h, au, sizeof(au), &r) == OOA_TRANSPORT_REJECTED);
    CHECK(r.error_offset == sizeof(au) + 194 && !r.burst_count);
    api.destroy(h);
}

static void hd_core_prefix(ooa_transport_receiver* receiver, const uint8_t* wire, const uint8_t* au) {
    /* The 16384-byte Core can hide a complete 8192-byte period. Only a
       contradictory declaration permits the receiver to relock there. */
    uint8_t prefix[34];
    memcpy(prefix, wire, sizeof(prefix));
    prefix[5] = 4; /* Pc 0x411, 512 samples on eight lanes */
    prefix[6] = 0x48;
    prefix[7] = 0x75; /* Pd 30024 */
    prefix[18] = 0x30;
    prefix[19] = 0x75; /* AU 30000 */
    prefix[20 + (5 ^ 1)] |= 3;
    prefix[20 + (6 ^ 1)] = 255; /* FSIZE 16383 */
    /* Reacquisition requires an independent AU. Wrap the same Core in
       ExSS 0 (fixtures/dts_embedded.py, packet) without an XLL wait. */
    uint8_t sync[48 + 1024] = {
        0x64, 0x58, 0x20, 0x25, 0, 5, 0xe0, 0x85, 0xf8, 0, 0x80, 0x80,
        0xff, 0xc2, 0xe0, 0x5f, 0, 0x78, 0, 0x80, 0, 0x80, 0x7f, 0xf0,
        0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x20, 0, 0, 0, 0, 0, 0, 0, 0, 0x63, 0xd9,
        2, 0xb0, 0x92, 0x61};
    memcpy(sync + 52, au + 4, 1024 - 4);
    ooa_transport* sender;
    ooa_transport_result result;
    CHECK(api.create(OOA_TRANSPORT_DTS_HD_2CH, &sender) == OOA_TRANSPORT_OK);
    CHECK(api.push(sender, sync, sizeof(sync), &result) == OOA_TRANSPORT_OK);
    const ooa_transport_burst* burst = &result.bursts[0];
    CHECK(burst->byte_count == 8192);
    const uint8_t changes[][2] = {
        {5, 0}, /* Possible prefix */
        {5, 1}, /* Pc 0x511 */
        {20 + (4 ^ 1), 0x80}, /* Termination */
        {20 + (8 ^ 1), 4}, /* 24 kHz */
    };
    for (unsigned i = 0; i < sizeof(changes) / sizeof(*changes); ++i) {
        const unsigned at = changes[i][0], mask = changes[i][1];
        prefix[at] ^= mask;
        ooa_transport_sync_unit out;
        CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
        CHECK(api.receive_dts(receiver, prefix, 33, &out.unit) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.receive_dts(receiver, prefix + 33, 1, &out.unit) ==
              (mask ? OOA_TRANSPORT_REJECTED : OOA_TRANSPORT_NEED_INPUT));
        CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
        CHECK(api.receive_dts_sync(receiver, prefix, sizeof(prefix), &out) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.receive_dts_sync(receiver, burst->bytes, burst->byte_count, &out) ==
              (mask ? OOA_TRANSPORT_OK : OOA_TRANSPORT_NEED_INPUT));
        if (mask) {
            CHECK(out.unit.byte_offset == sizeof(prefix) && out.discarded_bytes == sizeof(prefix));
            CHECK(out.unit.byte_count == sizeof(sync) && !memcmp(out.unit.bytes, sync, sizeof(sync)));
        }
        prefix[at] ^= mask;
    }
    api.destroy(sender);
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
    ooa_transport_receiver* receiver;
    ooa_transport_access_unit out;
    CHECK(api.create_dts_receiver(&receiver) == OOA_TRANSPORT_OK);
    const uint8_t* wire = second.bursts[0].bytes;
    CHECK(api.receive_dts(receiver, wire, 7, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(out.consumed_bytes == 7 && !out.bytes && !out.byte_count && !out.error);
    CHECK(api.receive_dts(receiver, NULL, 1, &out) == OOA_TRANSPORT_INVALID_ARGUMENT);
    CHECK(api.receive_dts(receiver, wire + 7, 8192 - 7, &out) == OOA_TRANSPORT_OK);
    CHECK(out.consumed_bytes == 8192 - 7 && !out.byte_offset && !out.first_carrier_frame);
    CHECK(out.mapping == OOA_TRANSPORT_DTS_IV_HD && out.bursts_per_au == 1);
    CHECK(out.carrier_rate_hz == 192000 && out.carrier_channels == 2 && out.carrier_frames == 2048);
    CHECK(!out.delay_factor && !out.nominal_delay_frames && !out.error);
    CHECK(out.bytes && out.byte_count == sizeof(au) && !memcmp(out.bytes, au, sizeof(au)));
    CHECK(api.receive_dts(receiver, NULL, 0, &out) == OOA_TRANSPORT_END);
    /* Pd and the wrapper agree on a 32-byte AU, but the completed Core
       header needs 1024 bytes. No padding or subsequent input is needed. */
    uint8_t short_au[34];
    memcpy(short_au, wire, sizeof(short_au));
    short_au[6] = 56;
    short_au[7] = 0;
    short_au[18] = 32;
    short_au[19] = 0;
    CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts(receiver, short_au, 33, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.receive_dts(receiver, short_au + 33, 1, &out) == OOA_TRANSPORT_REJECTED);
    CHECK(!out.byte_offset && out.error && !out.bytes && !out.byte_count);
    /* Core lengths 1021..1024 all put ExSS 0 at the same DWORD.
       The final length bits arrive in the fifth ExSS word. */
    enum { exss_word = 20 + 1024 + 10 };
    uint8_t aligned[8192];
    /* A second Type IV service occupies a separate part of each
       period. Split its preamble and payload at every byte. */
    memcpy(aligned, wire, sizeof(aligned));
    memcpy(aligned + 2048, wire, 8 + second.bursts[0].pd);
    aligned[2048 + 5] |= 0xa0; /* Bitstream 5 */
    CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
    for (unsigned i = 0; i < sizeof(aligned); ++i) {
        const int expected = i + 1 == sizeof(aligned) ? OOA_TRANSPORT_OK : OOA_TRANSPORT_NEED_INPUT;
        CHECK(api.receive_dts(receiver, aligned + i, 1, &out) == expected && out.consumed_bytes == 1);
    }
    CHECK(out.byte_count == sizeof(au) && !memcmp(out.bytes, au, sizeof(au)));
    CHECK(!out.byte_offset && out.carrier_frames == 2048 && out.carrier_channels == 2);
    memcpy(aligned, wire, sizeof(aligned));
    for (unsigned pad = 0; pad <= 3; ++pad) {
        aligned[20 + (7 ^ 1)] = (uint8_t)(au[7] - pad * 16);
        CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
        for (unsigned i = 0; i < exss_word; ++i)
            CHECK(api.receive_dts(receiver, aligned + i, 1, &out) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.receive_dts(receiver, aligned + exss_word, sizeof(aligned) - exss_word - 1, &out) ==
              OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.receive_dts(receiver, aligned + sizeof(aligned) - 1, 1, &out) == OOA_TRANSPORT_OK);
        CHECK(out.byte_count == sizeof(au) && out.bytes[7] == aligned[26] && !out.byte_offset);

        /* One extra AU byte still fits the same aligned Pd. Reject at
           the second Pa only once the ExSS size is known. */
        ++aligned[18];
        CHECK(api.receive_dts(receiver, aligned, exss_word - 1, &out) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.receive_dts(receiver, aligned + exss_word - 1, 1, &out) == OOA_TRANSPORT_REJECTED);
        CHECK(out.consumed_bytes == 1 && out.byte_offset == sizeof(aligned) && out.error && !out.bytes);
        --aligned[18];

        /* A matching length cannot make ExSS 1 the first directory.
           The index is already visible in the third ExSS word. */
        aligned[20 + 1024 + (5 ^ 1)] |= 0x40;
        CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
        CHECK(api.receive_dts(receiver, aligned, exss_word - 5, &out) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.receive_dts(receiver, aligned + exss_word - 5, 1, &out) == OOA_TRANSPORT_REJECTED);
        CHECK(!out.byte_offset && out.error && !out.bytes);
        aligned[20 + 1024 + (5 ^ 1)] &= 0x3f;
    }
    hd_core_prefix(receiver, wire, au);
    /* The ExSS directory becomes conclusive at its CRC, well before
       the remaining component and the end of the carrier period. */
    const size_t header_end = 20 + 1024 + sizeof(exss);
    memcpy(aligned, wire, header_end);
    aligned[header_end - 2] ^= 1;
    CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts(receiver, aligned, header_end - 1, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.receive_dts(receiver, aligned + header_end - 1, 1, &out) == OOA_TRANSPORT_REJECTED);
    CHECK(out.consumed_bytes == 1 && !out.byte_offset && out.error && !out.bytes);
    /* An empty HD payload cannot establish the carrier clock. */
    uint8_t empty[8192] = {0};
    memcpy(empty, wire, 18);
    empty[6] = 24; /* Wrapper padded to the 16-byte boundary, excluding Pa..Pd. */
    empty[7] = 0;
    CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts(receiver, empty, sizeof(empty), &out) == OOA_TRANSPORT_REJECTED);
    CHECK(out.error && *out.error && !out.byte_offset && !out.bytes && !out.byte_count);
    api.destroy_receiver(receiver);
    read_frames(pair, 8192, 0, 2048, 192000, 2, wire);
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

static const uint8_t uhd_sync[] = {
    0x40, 0x41, 0x1b, 0xf2, 0x2a, 0x18, 0x03, 0x20, 0x60, 0x73, 0x6e,
    11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25};

enum { uhd_period = 8192, uhd_au_bytes = 8 * uhd_period };

static void timed_delivery(void) {
    /* A queue read can span more than one AU. Leave the first IEC
       preamble split across two deliveries and resubmit the suffix. */
    enum { frames = 4096, period = 4 * frames };
    uint8_t wire[2 * period];
    ooa_transport* sender;
    ooa_transport_sequence seq;
    ooa_transport_delivery block;
    ooa_transport_receiver* h;
    ooa_transport_timed_unit out;
    CHECK(api.create_dts_uhd(2, 1, 4, &sender) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(sender, 2) == OOA_TRANSPORT_OK);
    for (unsigned i = 0; i < 2; ++i)
        CHECK(api.push_sequence(sender, uhd_sync, sizeof(uhd_sync), &seq) == OOA_TRANSPORT_OK);
    CHECK(api.create_dts_receiver(&h) == OOA_TRANSPORT_OK);
    CHECK(api.read_output(sender, wire, 4, &block) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts_timed(h, wire, &block, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(out.sync.unit.consumed_bytes == 4);
    CHECK(api.receive_dts_sync(h, wire, 4, &out.sync) == OOA_TRANSPORT_INVALID_STATE);
    CHECK(api.read_output(sender, wire, sizeof(wire), &block) == OOA_TRANSPORT_OK);
    const ooa_transport_delivery invalid[] = {
        {0, 192000, 2, 1, 4}, {1, 176400, 2, 1, 4}, {1, 192000, 8, 1, 16},
        {1, 192000, 2, 1, 3}, {1, 192000, 2, UINT32_MAX / 4 + 2, 4}, {UINT64_MAX, 192000, 2, 1, 4}};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        CHECK(api.receive_dts_timed(h, wire, &invalid[i], &out) == OOA_TRANSPORT_INVALID_ARGUMENT);
        CHECK(!out.sync.unit.consumed_bytes && !out.sync.unit.bytes);
    }
    CHECK(api.receive_dts_timed(h, wire, &block, &out) == OOA_TRANSPORT_OK);
    const uint32_t used = out.sync.unit.consumed_bytes;
    CHECK(used == period - 4 && !out.capture_first_carrier_frame && !out.missing_carrier_frames);
    block.first_carrier_frame += used / 4;
    block.carrier_frames -= used / 4;
    block.byte_count -= used;
    CHECK(api.receive_dts_timed(h, wire + used, &block, &out) == OOA_TRANSPORT_OK);
    CHECK(out.sync.unit.consumed_bytes == period && out.sync.unit.byte_offset == period);
    CHECK(out.capture_first_carrier_frame == frames && out.sync.unit.first_carrier_frame == frames);
    CHECK(!out.sync.segment_index && !out.sync.discarded_bytes && !out.missing_carrier_frames);
    CHECK(api.receive_dts_timed(h, wire, NULL, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.receive_dts_timed(h, NULL, NULL, &out) == OOA_TRANSPORT_END);
    CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts(h, wire + used, period, &out.sync.unit) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts_timed(h, wire + used, &block, &out) == OOA_TRANSPORT_INVALID_STATE);
    /* A bad reserved word is conclusive before any optional stuffing. */
    const uint8_t bad_pause[] = {0x72,0xf8,0x1f,0x4e,3,0,32,0,73,0,1,0};
    CHECK(api.receive_dts(h, bad_pause, sizeof(bad_pause), &out.sync.unit) == OOA_TRANSPORT_REJECTED);
    CHECK(out.sync.unit.byte_offset == period);
    api.destroy_receiver(h);
    api.destroy(sender);
}

static void timed_gaps(const uint8_t* wire) {
    /* A missing interval inside a sync AU breaks the sequence even if
       the surviving bytes would form a complete AU when concatenated. */
    const uint64_t start = (UINT64_C(1) << 40) + 31;
    enum { frames = 4096, burst = frames / 8 };
    ooa_transport_receiver* h;
    ooa_transport_timed_unit out;
    CHECK(api.create_dts_receiver(&h) == OOA_TRANSPORT_OK);
    ooa_transport_delivery block = {start, 192000, 8, frames, uhd_au_bytes};
    CHECK(api.receive_dts_timed(h, wire, &block, &out) == OOA_TRANSPORT_OK);
    CHECK(out.capture_first_carrier_frame == start && !out.missing_carrier_frames && !out.sync.segment_index);
    const ooa_transport_delivery first = {start + frames, 192000, 8, burst, uhd_period};
    CHECK(api.receive_dts_timed(h, wire, &first, &out) == OOA_TRANSPORT_NEED_INPUT);
    const ooa_transport_delivery rest = {start + frames + burst + 13, 192000, 8,
                                         2 * frames - burst, 2 * uhd_au_bytes - uhd_period};
    CHECK(api.receive_dts_timed(h, wire + uhd_period, &rest, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(out.sync.unit.consumed_bytes == rest.byte_count);
    block.first_carrier_frame = start + 3 * frames + 13 + 29;
    CHECK(api.receive_dts_timed(h, wire, &block, &out) == OOA_TRANSPORT_OK);
    CHECK(out.capture_first_carrier_frame == block.first_carrier_frame && out.missing_carrier_frames == 42);
    CHECK(out.sync.discarded_bytes == 2 * uhd_au_bytes && out.sync.unit.byte_offset == 3 * uhd_au_bytes);
    CHECK(out.sync.segment_index == 1 && !out.sync.unit.first_carrier_frame);
    CHECK(out.sync.unit.byte_count == sizeof(uhd_sync) && out.sync.unit.bytes);
    CHECK(!memcmp(out.sync.unit.bytes, uhd_sync, sizeof(uhd_sync)));
    block.first_carrier_frame += frames;
    CHECK(api.receive_dts_timed(h, wire + uhd_au_bytes, &block, &out) == OOA_TRANSPORT_OK);
    CHECK(out.capture_first_carrier_frame == block.first_carrier_frame && !out.missing_carrier_frames);
    CHECK(out.sync.segment_index == 1 && out.sync.unit.first_carrier_frame == frames && !out.sync.discarded_bytes);
    /* A clock jump at an AU boundary loses no captured bytes. */
    block.first_carrier_frame += frames + 1;
    CHECK(api.receive_dts_timed(h, wire, &block, &out) == OOA_TRANSPORT_OK);
    CHECK(out.sync.segment_index == 2 && !out.sync.unit.first_carrier_frame);
    CHECK(out.missing_carrier_frames == 1 && !out.sync.discarded_bytes);
    block.first_carrier_frame += frames + 5;
    CHECK(api.receive_dts_timed(h, wire + uhd_au_bytes, &block, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.receive_dts_timed(h, NULL, NULL, &out) == OOA_TRANSPORT_END);
    CHECK(out.missing_carrier_frames == 5 && out.sync.discarded_bytes == uhd_au_bytes);
    CHECK(api.receive_dts_timed(h, NULL, NULL, &out) == OOA_TRANSPORT_END);
    CHECK(!out.missing_carrier_frames && !out.sync.discarded_bytes);
    api.destroy_receiver(h);
}

static void live_recovery(const uint8_t* wire, uint32_t period) {
    /* Each 65536-byte candidate is already impossible when a complete
       shorter AU arrives. No further data, clock jump or EOF is available. */
    const uint8_t decoys[][20] = {
        /* Raw, fragment 1 without fragment 0. */
        {0x72, 0xf8, 0x1f, 0x4e, 0x11, 0x0d, 0xf0, 0xff, 0x40, 0x24},
        /* FEFE chunk size disagrees with Pd. */
        {0x72, 0xf8, 0x1f, 0x4e, 0x11, 0x0d, 0xf0, 0xff, 1, 0, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe, 7},
        /* A false associated service cannot reserve the next 65520
           bytes with a reserved bit, index 2 of 2, or broken first chunk. */
        {0x72, 0xf8, 0x1f, 0x4e, 0x11, 0x2d, 0xf0, 0xff, 0x40, 0x80},
        {0x72, 0xf8, 0x1f, 0x4e, 0x11, 0x2d, 0xf0, 0xff, 0x40, 0x28},
        {0x72, 0xf8, 0x1f, 0x4e, 0x11, 0x2d, 0xf0, 0xff, 1, 0, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe, 7},
        /* HD: the 40000-byte AU fits, but its aligned length disagrees with Pd. */
        {0x72, 0xf8, 0x1f, 0x4e, 0x11, 0x05, 0xe8, 0xff, 0, 1, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe, 0x40, 0x9c},
        /* The next Pa lands inside the padding of an interrupted period. */
        {0x72, 0xf8, 0x1f, 0x4e, 0x11, 0x0d, 3, 0, 0x40, 0x20, 0, 0x41},
        /* Raw: uhd_sync with a damaged FTOC CRC, then a prediction
           without an established stream. Both have valid MBControl. */
        {0x72, 0xf8, 0x1f, 0x4e, 0x11, 0x0d, 0xf0, 0xff, 0x40, 1, 0x1b, 0x41,
         0x2a, 0xf2, 3, 0x18, 0x60, 0x20, 0x6e, 0x72},
        {0x72, 0xf8, 0x1f, 0x4e, 0x11, 0x0d, 0xf0, 0xff, 0x71, 1, 0x42, 0xc4, 0x14, 0xe8, 0, 0x0b},
        /* FEFE and HD wrappers have valid lengths. The next Pa cannot
           be the compressed sync word that each wrapper requires. */
        {0x72, 0xf8, 0x1f, 0x4e, 0x11, 0x0d, 0xf0, 0xff, 1, 0, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe, 0xe4, 0xff},
        {0x72, 0xf8, 0x1f, 0x4e, 0x11, 0x05, 0xe8, 0xff, 0, 1, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe, 0xdc, 0xff},
    };
    ooa_transport_receiver* h;
    CHECK(api.create_dts_receiver(&h) == OOA_TRANSPORT_OK);
    for (unsigned i = 0; i < sizeof(decoys) / sizeof(*decoys); ++i) {
        ooa_transport_sync_unit out;
        CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
        for (unsigned j = 0; j < sizeof(decoys[i]); ++j)
            CHECK(api.receive_dts_sync(h, decoys[i] + j, 1, &out) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.receive_dts_sync(h, wire, period - 1, &out) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.receive_dts_sync(h, wire + period - 1, 1, &out) == OOA_TRANSPORT_OK);
        CHECK(out.unit.consumed_bytes == 1 && out.unit.byte_offset == sizeof(decoys[i]));
        CHECK(out.discarded_bytes == sizeof(decoys[i]) && !out.unit.first_carrier_frame);
        CHECK(out.unit.byte_count == sizeof(uhd_sync) && !memcmp(out.unit.bytes, uhd_sync, sizeof(uhd_sync)));

        const ooa_transport_delivery prefix = {71, 192000, 2, 5, 20};
        const ooa_transport_delivery block = {76, 192000, 2, period / 4, period};
        ooa_transport_timed_unit timed;
        CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
        CHECK(api.receive_dts_timed(h, decoys[i], &prefix, &timed) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.receive_dts_timed(h, wire, &block, &timed) == OOA_TRANSPORT_OK);
        CHECK(timed.capture_first_carrier_frame == 76 && !timed.missing_carrier_frames);
        CHECK(timed.sync.discarded_bytes == 20 && timed.sync.unit.consumed_bytes == period);

        /* A bad compressed sync is conclusive at Pa/Pb. After a short
           payload and four zero subframes, Pc distinguishes stream 0
           from a legal associated service at the same location. */
        CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
        ooa_transport_status status = api.receive_dts(h, decoys[i], sizeof(decoys[i]), &out.unit);
        if (status == OOA_TRANSPORT_NEED_INPUT) status = api.receive_dts(h, wire, 4, &out.unit);
        if (word(decoys[i] + 6) == 3) {
            CHECK(status == OOA_TRANSPORT_NEED_INPUT);
            status = api.receive_dts(h, wire + 4, 2, &out.unit);
        }
        CHECK(status == OOA_TRANSPORT_REJECTED && !out.unit.byte_offset && out.unit.error);
    }
    api.destroy_receiver(h);
}

static void sync_replay(void) {
    /* Place two unaligned two-lane periods inside a declared payload.
       A plausible outer candidate must survive until it fills or EOF. */
    enum { period = 16384, prefix = period / 2 + 1, end = prefix + 2 * period };
    static uint8_t capture[4 * period];
    ooa_transport* sender;
    ooa_transport_sequence seq;
    CHECK(api.create_dts_uhd(8, 1, 4, &sender) == OOA_TRANSPORT_OK);
    CHECK(api.push_sequence(sender, uhd_sync, sizeof(uhd_sync), &seq) == OOA_TRANSPORT_OK);
    CHECK(seq.bursts[0].byte_count == sizeof(capture));
    memcpy(capture, seq.bursts[0].bytes, sizeof(capture));
    /* A valid FTOC split at every byte cannot release the AU until the
       entire 65536-byte period, including the zero gap, has arrived. */
    ooa_transport_receiver* h;
    ooa_transport_sync_unit out;
    CHECK(api.create_dts_receiver(&h) == OOA_TRANSPORT_OK);
    for (unsigned i = 0; i < sizeof(capture); ++i) {
        const ooa_transport_status want = i + 1 == sizeof(capture) ? OOA_TRANSPORT_OK : OOA_TRANSPORT_NEED_INPUT;
        CHECK(api.receive_dts_sync(h, capture + i, 1, &out) == want && out.unit.consumed_bytes == 1);
    }
    CHECK(!out.discarded_bytes && !out.unit.byte_offset && out.unit.carrier_channels == 8);
    CHECK(out.unit.byte_count == sizeof(uhd_sync) && !memcmp(out.unit.bytes, uhd_sync, sizeof(uhd_sync)));
    /* A 12-byte FTOC, 3 bytes of metadata and 65504 bytes of
       opaque audio fill the declared Pd, including MBControl. */
    const uint8_t large[] = {0xf0, 0xff, 0x40, 1, 0x1b, 0x41, 0x2e, 0xf2,
                             3, 0x18, 0x57, 0x3f, 0x44, 0x80, 1, 0x8d, 8, 0};
    memcpy(capture + 6, large, sizeof(large));
    api.destroy(sender);
    CHECK(api.create_dts_uhd(2, 1, 4, &sender) == OOA_TRANSPORT_OK);
    CHECK(api.push_sequence(sender, uhd_sync, sizeof(uhd_sync), &seq) == OOA_TRANSPORT_OK);
    CHECK(seq.bursts[0].byte_count == period);
    const uint8_t* wire = seq.bursts[0].bytes;
    live_recovery(wire, period);
    memcpy(capture + prefix, wire, period);
    memcpy(capture + prefix + period, wire, period);
    /* Nested preambles are legal payload. Only corrupt the final
       stuffing byte after checking delivery of the entire outer AU. */
    CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts_sync(h, capture, sizeof(capture), &out) == OOA_TRANSPORT_OK);
    CHECK(!out.unit.byte_offset && out.unit.byte_count == 65519 && out.unit.carrier_channels == 8);
    /* The error bit is decisive as soon as Pd arrives. A search skips
       both inner periods even with a read boundary in the first one. */
    capture[4] |= 0x80;
    CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts(h, capture, 7, &out.unit) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.receive_dts(h, capture + 7, 1, &out.unit) == OOA_TRANSPORT_REJECTED);
    CHECK(out.unit.consumed_bytes == 1 && !out.unit.byte_offset && out.unit.error);
    CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts_sync(h, capture, period, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.receive_dts_sync(h, capture + period, 3 * period, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.receive_dts_sync(h, wire, period, &out) == OOA_TRANSPORT_OK);
    CHECK(out.unit.byte_offset == sizeof(capture) && out.discarded_bytes == sizeof(capture));
    capture[4] &= 0x7f;
    capture[sizeof(capture) - 1] = 1;
    /* Replay after bad stuffing. Only the first inner payload is
       flagged, so the second needs to survive the buffered skip. */
    capture[prefix + 4] |= 0x80;
    CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts_sync(h, capture, sizeof(capture), &out) == OOA_TRANSPORT_OK);
    CHECK(out.unit.byte_offset == prefix + period && out.discarded_bytes == prefix + period);
    capture[prefix + 4] &= 0x7f;
    for (unsigned eof = 0; eof <= 1; ++eof) {
        const uint32_t length = eof ? end + 3 : 4 * period;
        CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
        CHECK(api.receive_dts_sync(h, capture, length, &out) == (eof ? OOA_TRANSPORT_NEED_INPUT : OOA_TRANSPORT_OK));
        CHECK(out.unit.consumed_bytes == length);
        for (unsigned i = 0; i < 2; ++i) {
            if (eof || i) {
                CHECK(api.receive_dts_sync(h, eof ? NULL : wire, eof ? 0 : period, &out) == OOA_TRANSPORT_OK);
                CHECK(out.unit.consumed_bytes == 0);
            }
            CHECK(out.unit.byte_offset == prefix + i * period && out.unit.first_carrier_frame == i * 4096);
            CHECK(out.segment_index == 0 && out.discarded_bytes == (i ? 0 : prefix));
            CHECK(out.unit.byte_count == sizeof(uhd_sync) && out.unit.bytes);
            CHECK(!memcmp(out.unit.bytes, uhd_sync, sizeof(uhd_sync)));
        }
        if (!eof) {
            CHECK(api.receive_dts_sync(h, wire, period, &out) == OOA_TRANSPORT_OK);
            CHECK(out.unit.consumed_bytes == period && out.unit.byte_offset == length);
            CHECK(out.segment_index == 1 && out.discarded_bytes == length - end && !out.unit.first_carrier_frame);
        }
        CHECK(api.receive_dts_sync(h, NULL, 0, &out) == OOA_TRANSPORT_END);
        CHECK(out.segment_index == (eof ? 0u : 1u));
        CHECK(out.discarded_bytes == (eof ? 3u : 0u) && !out.unit.bytes);
        CHECK(api.receive_dts_sync(h, NULL, 0, &out) == OOA_TRANSPORT_END && !out.discarded_bytes);
    }
    /* A live pipe need not send another byte to release the second AU. */
    CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts_sync(h, capture, 4 * period, &out) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts_sync(h, wire, 0, &out) == OOA_TRANSPORT_OK);
    CHECK(!out.unit.consumed_bytes && out.unit.byte_offset == prefix + period);
    CHECK(api.receive_dts_sync(h, wire, 0, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.receive_dts_sync(h, wire, period, &out) == OOA_TRANSPORT_OK);
    CHECK(out.unit.byte_offset == 4 * period && out.segment_index == 1);

    /* Poll or announce a gap while an AU is buffered. Both calls must
       deliver it on the old clock before the new block can be consumed. */
    memmove(capture + prefix - 1, capture + prefix, 2 * period);
    const ooa_transport_delivery block = {71, 192000, 2, sizeof(capture) / 4, sizeof(capture)};
    const ooa_transport_delivery later = {71 + sizeof(capture) / 4 + 17, 192000, 2, period / 4, period};
    ooa_transport_timed_unit timed;
    for (unsigned gap = 0; gap <= 1; ++gap) {
        CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
        CHECK(api.receive_dts_timed(h, capture, &block, &timed) == OOA_TRANSPORT_OK);
        CHECK(timed.sync.unit.consumed_bytes == sizeof(capture) && timed.sync.discarded_bytes == prefix - 1);
        CHECK(timed.capture_first_carrier_frame == 71 + (prefix - 1) / 4 && !timed.missing_carrier_frames);
        CHECK(api.receive_dts_timed(h, wire, gap ? &later : NULL, &timed) == OOA_TRANSPORT_OK);
        CHECK(!timed.sync.unit.consumed_bytes && timed.sync.unit.first_carrier_frame == 4096);
        CHECK(timed.capture_first_carrier_frame == 71 + (prefix - 1 + period) / 4 && !timed.missing_carrier_frames);
        if (gap) {
            CHECK(api.receive_dts_timed(h, wire, &later, &timed) == OOA_TRANSPORT_OK);
            CHECK(timed.sync.unit.consumed_bytes == period && timed.sync.unit.byte_offset == sizeof(capture));
            CHECK(timed.capture_first_carrier_frame == later.first_carrier_frame && timed.missing_carrier_frames == 17);
            CHECK(timed.sync.segment_index == 1 && !timed.sync.unit.first_carrier_frame);
            CHECK(timed.sync.discarded_bytes == sizeof(capture) - (end - 1));
        }
        CHECK(api.receive_dts_timed(h, NULL, NULL, &timed) == OOA_TRANSPORT_END);
        CHECK(timed.sync.discarded_bytes == (gap ? 0 : sizeof(capture) - (end - 1)));
    }
    api.destroy_receiver(h);
    api.destroy(sender);
}

static void receive_uhd(const uint8_t* wire, int fefe, const uint8_t* next, uint32_t size) {
    ooa_transport_receiver* receiver;
    ooa_transport_access_unit out;
    CHECK(api.create_dts_receiver(&receiver) == OOA_TRANSPORT_OK);
    /* Break inside the second preamble. Offer the rest of both AUs together,
       then reoffer the unconsumed predictive AU using the reported cursor. */
    uint32_t cursor = uhd_period + 3;
    CHECK(api.receive_dts(receiver, wire, cursor, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(out.consumed_bytes == cursor && !out.bytes && !out.byte_count);
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(api.receive_dts(receiver, wire + cursor, 2 * uhd_au_bytes - cursor, &out) == OOA_TRANSPORT_OK);
        cursor += out.consumed_bytes;
        CHECK(cursor == (i + 1) * uhd_au_bytes && out.byte_offset == i * uhd_au_bytes);
        CHECK(out.first_carrier_frame == i * 4096 && out.carrier_frames == 4096);
        CHECK(out.carrier_rate_hz == 192000 && out.carrier_channels == 8 && out.bursts_per_au == 8);
        CHECK(out.mapping == (fefe ? OOA_TRANSPORT_DTS_IV_FEFE : OOA_TRANSPORT_DTS_IV_RAW));
        CHECK(out.delay_factor == 4 && out.nominal_delay_frames == 5120);
        CHECK(out.bytes && !out.error && out.byte_count == (i ? size : sizeof(uhd_sync)));
        CHECK(!memcmp(out.bytes, i ? next : uhd_sync, out.byte_count));
    }
    CHECK(api.receive_dts(receiver, NULL, 0, &out) == OOA_TRANSPORT_END);
    CHECK(!out.bytes && !out.byte_count && !out.error && !out.consumed_bytes);
    CHECK(api.receive_dts(receiver, NULL, 0, &out) == OOA_TRANSPORT_END);
    CHECK(api.receive_dts(receiver, wire, 1, &out) == OOA_TRANSPORT_INVALID_STATE);

    /* Ending between bursts identifies the unfinished AU. Ending inside
       the next period identifies that period instead. */
    for (unsigned tail = 0; tail <= 1; ++tail) {
        CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
        CHECK(api.receive_dts(receiver, wire, uhd_au_bytes, &out) == OOA_TRANSPORT_OK);
        CHECK(!out.first_carrier_frame && !out.byte_offset && !out.error);
        CHECK(api.receive_dts(receiver, wire + uhd_au_bytes, uhd_period + tail, &out) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(out.consumed_bytes == uhd_period + tail && !out.bytes && !out.byte_count);
        CHECK(api.receive_dts(receiver, NULL, 0, &out) == OOA_TRANSPORT_REJECTED);
        CHECK(out.error && *out.error && out.byte_offset == uhd_au_bytes + tail * uhd_period);
        CHECK(!out.bytes && !out.byte_count && !out.consumed_bytes);
        CHECK(api.receive_dts(receiver, wire, uhd_au_bytes, &out) == OOA_TRANSPORT_INVALID_STATE);
    }
    CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts(receiver, NULL, 0, &out) == OOA_TRANSPORT_REJECTED);
    CHECK(out.error && *out.error && !out.byte_offset);
    api.destroy_receiver(receiver);
}

static void uhd_associated_alignment(const uint8_t* wire, int fefe) {
    /* The 11-byte FTOC spans fragments of 4, 4 and 3 bytes. Pc and
       MBControl then require eight lanes. Byte 132 is only pair-aligned.
       Test both arrival orders with the last decisive byte held back. */
    uint8_t capture[uhd_au_bytes];
    ooa_transport_receiver* h;
    ooa_transport_access_unit out;
    CHECK(api.create_dts_receiver(&h) == OOA_TRANSPORT_OK);
    for (unsigned late = 0; late <= 1; ++late) {
        memcpy(capture, wire, sizeof(capture));
        const unsigned pa = (late ? 3 * uhd_period : 0) + 132;
        const unsigned end = late ? pa + 1 : 2 * uhd_period + (fefe ? 24 : 12);
        memcpy(capture + pa, wire, 24);
        capture[pa + 5] |= 0x20;
        CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
        CHECK(api.receive_dts(h, capture, end - 1, &out) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.receive_dts(h, capture + end - 1, 1, &out) == OOA_TRANSPORT_REJECTED);
        CHECK(out.consumed_bytes == 1 && !out.byte_offset && out.error && !out.bytes);
    }
    api.destroy_receiver(h);
}

static void sync_uhd(const uint8_t* wire) {
    ooa_transport_receiver* h;
    ooa_transport_sync_unit out;
    CHECK(api.create_dts_receiver(&h) == OOA_TRANSPORT_OK);
    /* Enter mid-sequence, then lose one byte of alignment after lock.
       A predictive AU must never reuse history across either gap. */
    uint64_t offset = 0;
    for (unsigned segment = 0; segment < 2; ++segment) {
        const unsigned start = segment ? uhd_au_bytes - 1 : 1;
        const unsigned skipped = 2 * uhd_au_bytes - start;
        CHECK(api.receive_dts_sync(h, wire + start, skipped, &out) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(out.unit.consumed_bytes == skipped && !out.unit.bytes);
        CHECK(api.receive_dts_sync(h, wire, 3, &out) == OOA_TRANSPORT_NEED_INPUT);
        CHECK(api.receive_dts_sync(h, wire + 3, uhd_au_bytes - 3, &out) == OOA_TRANSPORT_OK);
        CHECK(out.unit.consumed_bytes == uhd_au_bytes - 3 && out.unit.byte_offset == offset + skipped);
        CHECK(out.segment_index == segment && out.discarded_bytes == skipped && !out.unit.first_carrier_frame);
        CHECK(out.unit.byte_count == sizeof(uhd_sync) && out.unit.bytes);
        CHECK(!memcmp(out.unit.bytes, uhd_sync, sizeof(uhd_sync)));
        offset += skipped + uhd_au_bytes;
    }
    CHECK(api.receive_dts(h, wire, 1, &out.unit) == OOA_TRANSPORT_INVALID_STATE);
    CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts_sync(h, wire + uhd_au_bytes, uhd_au_bytes, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.receive_dts_sync(h, NULL, 0, &out) == OOA_TRANSPORT_REJECTED && out.unit.error);
    CHECK(api.receive_dts_sync(h, wire, 1, &out) == OOA_TRANSPORT_INVALID_STATE);
    CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
    /* An eight-lane pause ends after one carrier frame. Split both the
       stuffing and the following Pa/Pb, keeping the prediction live. */
    const uint8_t pause[16] = {0x72,0xf8,0x1f,0x4e,3,0,32,0,73};
    CHECK(api.receive_dts_sync(h, wire, uhd_au_bytes, &out) == OOA_TRANSPORT_OK);
    for (unsigned i = 0; i < sizeof(pause); ++i)
        CHECK(api.receive_dts_sync(h, pause + i, 1, &out) == OOA_TRANSPORT_NEED_INPUT);
    const uint8_t* next = wire + uhd_au_bytes;
    for (unsigned i = 0; i < 4; ++i)
        CHECK(api.receive_dts_sync(h, next + i, 1, &out) == OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.receive_dts_sync(h, next + 4, uhd_au_bytes - 4, &out) == OOA_TRANSPORT_OK);
    CHECK(out.unit.consumed_bytes == uhd_au_bytes - 4 && out.unit.first_carrier_frame == 4097);
    CHECK(out.unit.pause_carrier_frames == 1 && out.unit.first_gap_samples == 73);
    CHECK(!out.discarded_bytes && !out.segment_index && out.unit.byte_offset == uhd_au_bytes + sizeof(pause));
    CHECK(api.reset_receiver(h) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts(h, wire, uhd_au_bytes, &out.unit) == OOA_TRANSPORT_OK);
    CHECK(api.receive_dts_sync(h, wire, 1, &out) == OOA_TRANSPORT_INVALID_STATE);
    /* The corrupt second pause starts on the second stereo pair of
       carrier frame 1. Report its Pa, not the start of that frame. */
    uint8_t bad[48] = {0};
    memcpy(bad, pause, 12);
    memcpy(bad + 20, pause, 12);
    bad[30] = 1;
    CHECK(api.receive_dts(h, bad, sizeof(bad), &out.unit) == OOA_TRANSPORT_REJECTED);
    CHECK(out.unit.byte_offset == uhd_au_bytes + 20);
    api.destroy_receiver(h);
}

static void metadata_across_bursts(int fefe) {
    /* General mix at 48 kHz, 1024 ticks. Two four-byte metadata chunks
       precede opaque audio. The prediction omits CRC on the first chunk.
       The second CRC (c7 24) spans two equal-sized fragments in both AUs. */
    const uint8_t sync[44] = {
        0x40,0x41,0x1b,0xf2,0x39,0x00,0x30,0x14,0x12,0x12,0x41,0x05,0x40,0x9e,0x53,
        1,2,0x0e,0x7c,3,0x7f,0xc7,0x24};
    const uint8_t pred[38] = {
        0x71,0xc4,0x42,0xe8,0x2d,0x04,0x04,0x90,0x04,0x80,0xc2,0x88,
        1,2,3,4,3,0x7f,0xc7,0x24};
    enum { period = 8192 };
    uint8_t wire[2 * period];
    ooa_transport* sender;
    ooa_transport_receiver* receiver;
    CHECK((fefe ? api.create_dts_uhd_fefe : api.create_dts_uhd)(2, 2, 4, &sender) == OOA_TRANSPORT_OK);
    CHECK(api.create_dts_receiver(&receiver) == OOA_TRANSPORT_OK);
    for (unsigned i = 0; i < 3; ++i) {
        const uint8_t* data = i ? pred : sync;
        const uint32_t size = i ? sizeof(pred) : sizeof(sync);
        ooa_transport_sequence seq;
        ooa_transport_access_unit out;
        CHECK(api.push_sequence(sender, data, size, &seq) == OOA_TRANSPORT_OK && seq.burst_count == 2);
        for (unsigned b = 0; b < 2; ++b) {
            CHECK(seq.bursts[b].byte_count == period);
            memcpy(wire + b * period, seq.bursts[b].bytes, period);
        }
        /* First payload word of burst 1. MBControl shares it in raw mode. */
        const unsigned word = period + 8 + (fefe ? 12 : 0);
        const unsigned end = word + 2;
        const unsigned crc = word + (fefe ? 1 : 0);
        if (i == 0) {
            /* When both periods arrive together, the first CRC is checked
               in the prefix and the second only at final AU validation. */
            wire[crc] ^= 1;
            CHECK(api.receive_dts(receiver, wire, sizeof(wire), &out) == OOA_TRANSPORT_REJECTED);
            CHECK(!out.byte_offset && !out.byte_count && !out.bytes);
            CHECK(api.reset_receiver(receiver) == OOA_TRANSPORT_OK);
            wire[crc] ^= 1;
        }
        if (i == 2) wire[crc] ^= 1;
        CHECK(api.receive_dts(receiver, wire, end - 1, &out) == OOA_TRANSPORT_NEED_INPUT);
        const ooa_transport_status status = api.receive_dts(receiver, wire + end - 1, 1, &out);
        CHECK(out.consumed_bytes == 1 && !out.byte_count && !out.bytes);
        if (i == 2) {
            CHECK(status == OOA_TRANSPORT_REJECTED && out.byte_offset == i * sizeof(wire));
        } else {
            CHECK(status == OOA_TRANSPORT_NEED_INPUT);
            CHECK(api.receive_dts(receiver, wire + end, sizeof(wire) - end, &out) == OOA_TRANSPORT_OK);
            CHECK(out.byte_offset == i * sizeof(wire) && out.first_carrier_frame == i * 4096);
            CHECK(out.byte_count == size && !memcmp(out.bytes, data, size));
        }
    }
    api.destroy_receiver(receiver);
    api.destroy(sender);
}

static void uhd(int fefe) {
    metadata_across_bursts(fefe);
    const uint8_t next[17] = {0x71,0xc4,0x42,0xe8,0x14,0x0b};
    ooa_transport* handle;
    ooa_transport_result old;
    ooa_transport_sequence result;
    ooa_transport_status(OOA_TRANSPORT_CALL* create)(uint32_t, uint32_t, uint32_t, ooa_transport**) =
        fefe ? api.create_dts_uhd_fefe : api.create_dts_uhd;
    CHECK(create(4, 8, 1, &handle) == OOA_TRANSPORT_INVALID_ARGUMENT && !handle);
    CHECK(create(8, 16, 1, &handle) == OOA_TRANSPORT_INVALID_ARGUMENT && !handle);
    CHECK(create(8, 8, 3, &handle) == OOA_TRANSPORT_INVALID_ARGUMENT && !handle);
    CHECK(create(8, 8, 4, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.prepare_output(handle, 7) == OOA_TRANSPORT_INVALID_ARGUMENT);
    CHECK(api.prepare_output(handle, 8) == OOA_TRANSPORT_OK);
    CHECK(api.push(handle, uhd_sync, sizeof(uhd_sync), &old) == OOA_TRANSPORT_INVALID_ARGUMENT && !old.burst_count);
    CHECK(api.push_sequence(handle, uhd_sync, sizeof(uhd_sync), &result) == OOA_TRANSPORT_OK);
    CHECK(result.burst_count == 8);
    static uint8_t wire[2 * uhd_au_bytes];
    unsigned cursor = 0;
    for (unsigned i = 0; i < 8; ++i) {
        const ooa_transport_burst* b = &result.bursts[i];
        const unsigned n = i < 2 ? 4 : 3;
        const uint8_t header[] = {(uint8_t)(0x61 | (i << 2)), 1, 0, 0, 0, 0, 0, 0, 0xfe, 0xfe, 0, (uint8_t)n};
        const unsigned prefix = fefe ? sizeof(header) : 1;
        carrier(b, 192000, 8, 512, 0x0a11, prefix + n);
        payload(b, 8, header, prefix);
        for (unsigned j = 0; j < n; ++j) CHECK(b->bytes[8 + ((prefix + j) ^ 1)] == uhd_sync[cursor++]);
        for (unsigned j = b->pd; j < b->byte_count - 8; ++j) CHECK(b->bytes[8 + (j ^ 1)] == 0);
        memcpy(wire + uhd_period * i, b->bytes, uhd_period);
    }
    CHECK(cursor == sizeof(uhd_sync));
    read_frames(handle, uhd_au_bytes - 16, 0, 4095, 192000, 8, wire);
    CHECK(api.push_sequence(handle, next, sizeof(next), &result) == OOA_TRANSPORT_OUTPUT_FULL);
    CHECK(!result.burst_count && !result.error);
    read_frames(handle, 16, 4095, 1, 192000, 8, wire + uhd_au_bytes - 16);
    CHECK(api.push_sequence(handle, next, sizeof(next), &result) == OOA_TRANSPORT_OK && result.burst_count == 8);
    for (unsigned i = 0; i < 8; ++i) {
        CHECK(result.bursts[i].byte_count == uhd_period);
        memcpy(wire + uhd_au_bytes + i * uhd_period, result.bursts[i].bytes, uhd_period);
    }
    receive_uhd(wire, fefe, next, sizeof(next));
    uhd_associated_alignment(wire, fefe);
    sync_uhd(wire);
    timed_gaps(wire);
    CHECK(api.finish(handle, &old) == OOA_TRANSPORT_OK && !old.burst_count);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    no_output(handle, 16, OOA_TRANSPORT_NEED_INPUT);
    CHECK(api.push_sequence(handle, next, sizeof(next), &result) == OOA_TRANSPORT_REJECTED);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.finish(handle, &old) == OOA_TRANSPORT_REJECTED);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    uint8_t combined[sizeof(uhd_sync) + sizeof(next)];
    memcpy(combined, uhd_sync, sizeof(uhd_sync));
    memcpy(combined + sizeof(uhd_sync), next, sizeof(next));
    CHECK(api.push_sequence(handle, combined, sizeof(combined), &result) == OOA_TRANSPORT_REJECTED);
    CHECK(result.error_offset == sizeof(uhd_sync) && !result.burst_count);
    CHECK(api.reset(handle) == OOA_TRANSPORT_OK);
    CHECK(api.push_sequence(handle, uhd_sync, sizeof(uhd_sync), &result) == OOA_TRANSPORT_OK);
    read_frames(handle, uhd_au_bytes, 0, 4096, 192000, 8, wire);
    api.destroy(handle);
}

static void uhd_capacity(unsigned channels, unsigned count, unsigned n) {
    /* 48 kHz, 1024 ticks. Eight-byte predictive FTOC with a 16-bit audio
       length (prefix 111). Fill the FEFE period exactly, then exceed it by
       one byte on the first fragment of the next AU. */
    static uint8_t au[65509] = {0x71,0xc4,0x42,0xe8,0x1f};
    const unsigned size = n * count;
    const unsigned length = size - 8 - (512 + 2048 + 8192);
    au[5] = (uint8_t)(0x80 | (length >> 9));
    au[6] = (uint8_t)(length >> 1);
    au[7] = (uint8_t)(length << 7);
    for (unsigned i = 8; i <= size; ++i) au[i] = (uint8_t)i;
    ooa_transport* handle;
    ooa_transport_sequence r;
    CHECK(api.create_dts_uhd_fefe(channels, count, 1, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.push_sequence(handle, uhd_sync, sizeof(uhd_sync), &r) == OOA_TRANSPORT_OK);
    CHECK(api.push_sequence(handle, au, size, &r) == OOA_TRANSPORT_OK && r.burst_count == count);
    for (unsigned i = 0; i < count; ++i) {
        const ooa_transport_burst* b = &r.bursts[i];
        CHECK(b->pd == n + 12 && b->byte_count == n + 28 && word(b->bytes + 18) == n);
        payload(b, 20, au + n * i, n);
        for (unsigned j = n + 20; j < b->byte_count; ++j) CHECK(!b->bytes[j]);
    }
    au[7] |= 0x80;
    CHECK(api.push_sequence(handle, au, size + 1, &r) == OOA_TRANSPORT_REJECTED);
    CHECK(!r.burst_count && r.error && r.error_offset == sizeof(uhd_sync) + size);
    api.destroy(handle);
    CHECK(api.create_dts_uhd(channels, count, 1, &handle) == OOA_TRANSPORT_OK);
    CHECK(api.push_sequence(handle, uhd_sync, sizeof(uhd_sync), &r) == OOA_TRANSPORT_OK);
    CHECK(api.push_sequence(handle, au, size + 1, &r) == OOA_TRANSPORT_OK && r.burst_count == count);
    CHECK(r.bursts[0].pd == n + 2);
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

/* dts-compatible P or dts-hd-2ch, then SEGMENT [-- SEGMENT ...].
 * A segment is the expected carrier file, the rejected call and its
 * offset, then one file per AU.
 * The call is - for none, or the zero-based AU index, where the AU count
 * names finish. Bursts before a rejection must match the carrier file.
 * One handle serves every segment, with reset in between, so each later
 * segment also checks recovery. */
static int dts_files(int argc, char** argv) {
    CHECK(argc >= 4);
    ooa_transport* handle;
    const int hd = !strcmp(argv[1], "dts-hd-2ch");
    if (hd) CHECK(api.create(OOA_TRANSPORT_DTS_HD_2CH, &handle) == OOA_TRANSPORT_OK);
    else CHECK(api.create_dts_compatible((uint32_t)strtoul(argv[2], NULL, 10), &handle) == OOA_TRANSPORT_OK);
    for (int i = hd ? 2 : 3; i < argc; ++i) {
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
    if (argc > 1 && (!strcmp(argv[1], "dts-compatible") || !strcmp(argv[1], "dts-hd-2ch"))) {
        CHECK(ooa_transport_get_api(OOA_TRANSPORT_ABI_MAJOR, 4, sizeof(api), &api) == OOA_TRANSPORT_OK);
        return dts_files(argc, argv);
    }
    CHECK(argc == 3);
    negotiate();
    ooa_transport* invalid;
    CHECK(api.create(0, &invalid) == OOA_TRANSPORT_INVALID_ARGUMENT && !invalid);
    CHECK(api.create_dts_compatible(8, &invalid) == OOA_TRANSPORT_INVALID_ARGUMENT && !invalid);
    ac3(argv[1], 0);
    ac3(argv[2], 1);
    eac3_stream();
    eac3_dependent_queue();
    peek_periods();
    dts();
    sync_replay();
    timed_delivery();
    uhd(0);
    uhd(1);
    uhd_capacity(2, 8, 2020);
    uhd_capacity(8, 1, 65508);
    mat();
    return 0;
}
