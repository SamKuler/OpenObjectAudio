// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define END_FIELD(T, field) (offsetof(T, field) + sizeof(((T*)0)->field))

static ooa_api_v1 api;
static const uint64_t epoch = UINT64_C(0x10000002a);

/* ac4_mono_cli.frame(17, 1, 44100) and a dependent frame with X[85] = -256. */
static const uint8_t mono[][23] = {
    {0xac, 0x40, 0x00, 0x13, 0x01, 0x13, 0x74, 0x00, 0x00, 0x83, 0x01, 0x60,
     0x00, 0x0c, 0x28, 0x83, 0xc4, 0x0e, 0xc2, 0x00, 0xb8, 0x01, 0x00},
    {0xac, 0x40, 0x00, 0x13, 0x01, 0x23, 0x54, 0x00, 0x00, 0x03, 0x01, 0x60,
     0x00, 0x0c, 0x28, 0x83, 0xc4, 0x09, 0xc2, 0x00, 0xb8, 0x01, 0x00}
};

/* ac4_rate_cli.coded_frame(3, seq, True) with ac4_metadata_cli tools.
   1019 carries a default DRC curve and hybrid stereo dialogue. Dependent
   1020 carries one aligned EMDF payload, extended length and CRC (0x18005). */
static const uint8_t stereo[] = {
    0xac, 0x40, 0x00, 0x1b, 0x3f, 0xb4, 0xf4, 0x00, 0x02, 0x10, 0x60, 0x4c,
    0x00, 0x10, 0x30, 0x41, 0x03, 0x20, 0x02, 0x04, 0xbe, 0x00, 0xb8, 0x1a,
    0x20, 0x24, 0x73, 0x43, 0x40, 0x00, 0x24,
    0xac, 0x41, 0xff, 0xff, 0x00, 0x00, 0x1d, 0x3f, 0xc4, 0xd4, 0x00, 0x02,
    0x00, 0x60, 0x54, 0x00, 0x10, 0x30, 0x41, 0x03, 0x20, 0x02, 0x04, 0xbe,
    0x00, 0xc2, 0x01, 0x08, 0xc1, 0x89, 0x82, 0x00, 0x3f, 0xee, 0xea, 0x80,
    0x55, 0xe8
};
enum { first = 31, second = sizeof(stereo) - first, raw_first = first - 4, raw_second = second - 7 - 2 };
enum { through_pcm = END_FIELD(ooa_ac4_block, pcm) };

static size_t block_minimum(void) {
#if OOA_ABI_MINOR >= 133
    if (api.abi_minor >= 133) return END_FIELD(ooa_ac4_block, channel_signal_mask);
#endif
#if OOA_ABI_MINOR >= 112
    if (api.abi_minor >= 112) return END_FIELD(ooa_ac4_block, distribute_bed_channels);
#endif
#if OOA_ABI_MINOR >= 109
    if (api.abi_minor >= 109) return END_FIELD(ooa_ac4_block, slots);
#endif
#if OOA_ABI_MINOR >= 91
    if (api.abi_minor >= 91) return END_FIELD(ooa_ac4_block, object_anchors);
#endif
#if OOA_ABI_MINOR >= 90
    if (api.abi_minor >= 90) return END_FIELD(ooa_ac4_block, object_widths);
#endif
#if OOA_ABI_MINOR >= 85
    if (api.abi_minor >= 85) return END_FIELD(ooa_ac4_block, presentation_id_present);
#endif
#if OOA_ABI_MINOR >= 84
    if (api.abi_minor >= 84) return END_FIELD(ooa_ac4_block, audio_frame_rate_index);
#endif
#if OOA_ABI_MINOR >= 82
    if (api.abi_minor >= 82) return END_FIELD(ooa_ac4_block, object_divergence);
#endif
#if OOA_ABI_MINOR >= 80
    if (api.abi_minor >= 80) return END_FIELD(ooa_ac4_block, object_zones);
#endif
    return END_FIELD(ooa_ac4_block, object_updates);
}

static ooa_ac4_reader* create(ooa_ac4_config config, ooa_status expected) {
    ooa_ac4_reader* reader = (ooa_ac4_reader*)1;
    CHECK(api.ac4_create(&config, &reader) == expected);
    CHECK((reader != NULL) == (expected == OOA_OK));
    return reader;
}

static void push(ooa_ac4_reader* reader, const uint8_t* data, uint32_t size, ooa_ac4_block* b,
                 ooa_status expected, uint32_t bytes) {
    uint32_t used = UINT32_MAX;
    ooa_status status = api.ac4_push(reader, data, size, &used, b);
    if (status != expected || used != bytes) {
        fprintf(stderr, "push(%u) returned %d and consumed %u, expected %d and %u\n",
                size, status, used, expected, bytes);
        exit(1);
    }
}

static void guard(const ooa_ac4_block* b, size_t capacity) {
    CHECK(b->struct_size == capacity);
    for (size_t i = capacity; i < sizeof(*b); ++i) CHECK(((const unsigned char*)b)[i] == 0xa5);
}

static void check_stereo(const ooa_ac4_block* b, unsigned au, int raw, float* samples) {
    CHECK(b->struct_size == sizeof(*b) && b->written_size >= END_FIELD(ooa_ac4_block, emdf_payloads));
    CHECK(b->required_size >= block_minimum() && b->epoch == (raw ? 0 : epoch));
#if OOA_ABI_MINOR >= 133
    if (api.abi_minor >= 133) CHECK(!b->channel_signal_mask);
#endif
    CHECK(b->access_unit == au && b->start_sample == (au ? 1602 : 0));
    CHECK(b->source_byte_offset == (au ? (raw ? raw_first : first) : 0));
    CHECK(b->source_bytes == (raw ? (au ? raw_second : raw_first) : (au ? second : first)));
    CHECK(b->sample_rate == 48000 && b->channels == 2 && b->channel_mode == 1 && b->frames == (au ? 1601u : 1602u));
    CHECK(b->frame_rate_index == 3 && b->sequence_counter == 1019 + au && b->independent == !au);
#if OOA_ABI_MINOR >= 84
    if (api.abi_minor >= 84)
        CHECK(b->written_size >= block_minimum() && b->rate_fraction == 1 && b->audio_frame_rate_index == 3);
#endif
#if OOA_ABI_MINOR >= 85
    if (api.abi_minor >= 85)
        CHECK(b->presentation_index == 0 && b->presentation_count == 1 && !b->presentation_id_present);
#endif
#if OOA_ABI_MINOR >= 90
    if (api.abi_minor >= 90) CHECK(!b->object_widths);
#endif
#if OOA_ABI_MINOR >= 91
    if (api.abi_minor >= 91) CHECK(!b->object_anchors);
#endif
#if OOA_ABI_MINOR >= 109
    if (api.abi_minor >= 109) CHECK(!b->slots);
#endif
    CHECK(b->lookahead_access_units == 1 && b->input_dialnorm_dbfs == (au ? -24.25 : -23));
    CHECK(b->drc_present == !au && b->dialogue_present == !au && b->emdf_payloads == au);

    /* Direct IMDCT and convolution from ac4_rate_cli.reference/filtered_at.
       L[3]=128, R[1]=-64. Truncate each input at 3072 before filtering.
       Output m starts at source position (6406 + m) * 960/1001 - 4*1536. */
    static const double expected[][3][2] = {
        {{0.000034219849, 0.000017087980}, {-0.009180488908, 0.001974340927}, {-0.059115901124, -0.029502756486}},
        {{-0.058656840191, -0.029388894785}, {-0.069268735681, 0.032377558046}, {-0.067210509962, -0.033484070123}}
    };
    const uint32_t probes[] = {0, 777, b->frames - 1};
    CHECK(b->pcm);
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned ch = 0; ch < 2; ++ch)
            CHECK(fabs(b->pcm[2 * probes[i] + ch] - expected[au][i][ch]) < 5e-8);
    const size_t length = 2 * b->frames * sizeof(float);
    float* saved = samples + 2 * b->start_sample;
    if (raw) memcpy(saved, b->pcm, length);
    else CHECK(memcmp(saved, b->pcm, length) == 0);
}

static void delayed(ooa_ac4_reader* reader, int raw, float* samples) {
    ooa_ac4_block b = {.struct_size = sizeof(b)};
    if (raw) {
        push(reader, stereo + 4, raw_first, &b, OOA_NEED_INPUT, raw_first);
        push(reader, NULL, raw_second, &b, OOA_INVALID_ARGUMENT, 0);
        memset(&b, 0xa5, sizeof(b));
        b.struct_size = through_pcm - 1;
        push(reader, stereo + first + 7, raw_second, &b, OOA_ABI_MISMATCH, 0);
        guard(&b, through_pcm - 1);
        b.struct_size = sizeof(b);
        push(reader, stereo + first + 7, raw_second, &b, OOA_OK, raw_second);
    } else {
        /* An oversized chunk stops at the first AU even during priming.
           Split the second across its sync word, length, payload and CRC. */
        push(reader, stereo, 2, &b, OOA_NEED_INPUT, 2);
        push(reader, stereo + 2, sizeof(stereo) - 2, &b, OOA_NEED_INPUT, first - 2);
        for (size_t i = first; i < sizeof(stereo); ++i)
            push(reader, stereo + i, 1, &b, i + 1 == sizeof(stereo) ? OOA_OK : OOA_NEED_INPUT, 1);
    }
    check_stereo(&b, 0, raw, samples);
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = through_pcm - 1;
    CHECK(api.ac4_finish(reader, &b) == OOA_ABI_MISMATCH);
    guard(&b, through_pcm - 1);
    b.struct_size = sizeof(b);
    CHECK(api.ac4_finish(reader, &b) == OOA_OK);
    check_stereo(&b, 1, raw, samples);
    if (raw) push(reader, stereo + 4, raw_first, &b, OOA_INVALID_STATE, 0);
    else push(reader, stereo, first, &b, OOA_INVALID_STATE, 0);
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
}

static void framing_error(ooa_ac4_reader* reader, ooa_status error) {
    ooa_ac4_block b = {.struct_size = sizeof(b)};
    CHECK(api.ac4_reset(reader, epoch + 1) == OOA_OK);
    push(reader, stereo, sizeof(stereo), &b, OOA_NEED_INPUT, first);
    push(reader, stereo + first, second - 1, &b, OOA_NEED_INPUT, second - 1);
    if (error == OOA_CORRUPT) {
        const uint8_t wrong = stereo[sizeof(stereo) - 1] ^ 1;
        push(reader, &wrong, 1, &b, OOA_CORRUPT, 0);
    }
    CHECK(api.ac4_finish(reader, &b) == error);
    push(reader, stereo, first, &b, error, 0);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.ac4_diagnostic(reader, &d) == OOA_OK && d.status == error && d.epoch == epoch + 1);
    CHECK(d.stage == OOA_STAGE_FRAMING && d.message && d.message[0]);
    CHECK(d.au_known && d.access_unit == 1 && d.byte_known && d.source_byte_offset == first);
}

enum overflow_point { transform, filter_on_push, filter_on_finish };

static void pcm_overflow(ooa_ac4_reader* reader, enum overflow_point point) {
    /* ac4_rate_cli.coded_frame(3, 0, False), followed by 16 separate 96-point
       windows with nine bands each. Book 3 codes (0,0,0,+2) at scale 67,
       then 70 SNF deltas of +4 and 73 escapes. Direct IMDCT peaks at
       0.95287 * FLT_MAX. Convolution reaches 1.00461 * FLT_MAX at m=1508. */
    uint8_t tone[] = {
        0xac, 0x40, 0x00, 0x11, 0x00, 0x04, 0xf4, 0x00, 0x00, 0x20, 0xc0, 0x48,
        0x00, 0x08, 0x20, 0x88, 0x19, 0x00, 0xb8, 0x01, 0x00
    };
    uint8_t rising[] = {
        0xac, 0x40, 0x00, 0x81, 0x00, 0x14, 0xf4, 0x00, 0x00, 0x20, 0xc3, 0xc8, 0x00, 0xe8,
        0x01, 0x20, 0x00, 0x0c, 0x07, 0x01, 0xc8, 0x72, 0x1c, 0x87, 0x21, 0xc8, 0x72, 0x1c,
        0x87, 0x21, 0xc8, 0x72, 0x1c, 0x87, 0x21, 0xc8, 0x72, 0x1c, 0x83, 0x48, 0x71, 0xc7,
        0x1c, 0x71, 0xc7, 0x1c, 0x71, 0xc7, 0x1c, 0x71, 0xc7, 0x1c, 0x71, 0xc7, 0x1c, 0x71,
        0xc7, 0x1c, 0x71, 0xc7, 0x1c, 0x71, 0xc7, 0x1c, 0x71, 0xc7, 0x1c, 0x71, 0xc7, 0x1c,
        0x71, 0xc7, 0x1c, 0x71, 0xc7, 0x1c, 0x71, 0xc7, 0x1c, 0x71, 0xc7, 0x1c, 0x71, 0xc7,
        0x1c, 0x71, 0xc7, 0x1c, 0x71, 0xc7, 0x1c, 0x71, 0xc7, 0x33, 0x33, 0x33, 0x33, 0x33,
        0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33,
        0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x33,
        0x33, 0x33, 0x33, 0x30, 0xb8, 0x01, 0x00
    };
    ooa_ac4_block b = {.struct_size = sizeof(b)};
    CHECK(api.ac4_reset(reader, epoch) == OOA_OK);
    push(reader, tone, sizeof(tone), &b, OOA_NEED_INPUT, sizeof(tone));
    if (point == transform) {
        rising[40] += 0x20; /* Scale 68 overflows in the current AU before resampling. */
        push(reader, rising, sizeof(rising), &b, OOA_CORRUPT, 0);
    } else {
        push(reader, rising, sizeof(rising), &b, OOA_OK, sizeof(rising));
        CHECK(b.access_unit == 0 && b.frames == 1601);
        if (point == filter_on_push) {
            tone[5] = 0x24; /* Sequence 2 supplies lookahead for AU 1. */
            push(reader, tone, sizeof(tone), &b, OOA_CORRUPT, 0);
        } else {
            CHECK(api.ac4_finish(reader, &b) == OOA_CORRUPT);
        }
    }
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.ac4_diagnostic(reader, &d) == OOA_OK && d.status == OOA_CORRUPT);
    CHECK(d.au_known && d.access_unit == 1 && d.byte_known && d.source_byte_offset == sizeof(tone));
}

static void immediate(ooa_ac4_reader* reader) {
    /* Reset discards the partial frame and pending stereo block. The new
       epoch uses 44.1 kHz mono and emits each AU immediately. */
    CHECK(api.ac4_reset(reader, epoch + 2) == OOA_OK);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.ac4_diagnostic(reader, &d) == OOA_OK && d.status == OOA_OK);
    ooa_ac4_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = through_pcm;
    push(reader, mono[0], sizeof(mono[0]), &b, OOA_OK, sizeof(mono[0]));
    CHECK(b.written_size == through_pcm && b.required_size >= block_minimum());
    guard(&b, through_pcm);
    CHECK(b.epoch == epoch + 2 && !b.access_unit && !b.start_sample && !b.source_byte_offset);
    CHECK(b.sample_rate == 44100 && b.frames == 2048 && b.channels == 1);
    /* ac4_mono_cli.reference() samples across the overlap boundary. */
    CHECK(b.pcm && fabs(b.pcm[2047] - 0.093990475926) < 2e-8);
    b.struct_size = sizeof(b);
#if OOA_ABI_MINOR >= 84
    /* An ordinary reader may receive a prefix ending inside the last field. */
    if (api.abi_minor >= 84) b.struct_size = END_FIELD(ooa_ac4_block, rate_fraction) + 1;
#endif
    push(reader, mono[1], sizeof(mono[1]), &b, OOA_OK, sizeof(mono[1]));
#if OOA_ABI_MINOR >= 84
    if (api.abi_minor >= 84) {
        CHECK(b.written_size == END_FIELD(ooa_ac4_block, rate_fraction) && b.rate_fraction == 1);
        CHECK(((const unsigned char*)&b)[b.written_size] == 0xa5);
        guard(&b, END_FIELD(ooa_ac4_block, rate_fraction) + 1);
    }
#endif
    CHECK(b.access_unit == 1 && b.source_byte_offset == sizeof(mono[0]) && b.start_sample == 2048);
    CHECK(b.sequence_counter == 18 && !b.independent && !b.lookahead_access_units && b.frame_rate_index == 13);
    CHECK(b.frames == 2048 && b.pcm && fabs(b.pcm[0] - 0.082487185697) < 2e-8);
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    push(reader, mono[0], sizeof(mono[0]), &b, OOA_INVALID_STATE, 0);
}

static void multichannel(ooa_ac4_config config) {
    /* ac4_surround_cli.frame(4, 1). Direct IMDCT at sample 1500,
       in L, R, C, Ls, Rs, LFE order. */
    static const uint8_t packet[] = {
        0xac, 0x40, 0x00, 0x25, 0x00, 0x17, 0x74, 0x40, 0x07, 0x08, 0x30, 0x3a,
        0x00, 0x30, 0x04, 0x40, 0xf7, 0x80, 0x41, 0x84, 0x20, 0x73, 0x80, 0x42,
        0xab, 0x63, 0x09, 0x84, 0x2c, 0xba, 0x04, 0x34, 0x34, 0x10, 0x84, 0x37,
        0x32, 0x00, 0xc0, 0x01, 0x00
    };
    static const double expected[] = {
        0.003355512314, 0.001824289759, -0.0003629827243, 0.004155116279, 0.004016390184, -0.005392347663
    };
    ooa_ac4_block b = {.struct_size = sizeof(b)};
    ooa_ac4_reader* reader = create(config, OOA_OK);
    push(reader, packet, sizeof(packet), &b, OOA_UNSUPPORTED, 0);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.ac4_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED && d.stage == OOA_STAGE_BASE);
    api.ac4_destroy(reader);

    config.required_flags = OOA_AC4_ASF_MULTICHANNEL;
    reader = create(config, OOA_OK);
    push(reader, mono[0], sizeof(mono[0]), &b, OOA_OK, sizeof(mono[0]));
    CHECK(b.channels == 1 && b.channel_mode == 0 && b.epoch == epoch);
    CHECK(api.ac4_reset(reader, epoch + 1) == OOA_OK);
    push(reader, packet, sizeof(packet), &b, OOA_OK, sizeof(packet));
    CHECK(b.epoch == epoch + 1 && !b.access_unit && !b.source_byte_offset && !b.start_sample);
    CHECK(b.channels == 6 && b.channel_mode == 4 && b.frames == 2048 && b.sample_rate == 48000 && b.pcm);
    for (unsigned ch = 0; ch < b.channels; ++ch)
        CHECK(fabs(b.pcm[1500 * b.channels + ch] - expected[ch]) < 2e-8);
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);
}

static void seven_channels(ooa_ac4_config config) {
    /* ac4_surround_cli.frame(10, 1, 2). Independent cosine sums for
       L,R,C,Ls,Rs,Tfl,Tfr,LFE after both SAP stages, sample 1500. */
    static const uint8_t packet[] = {
        0xac, 0x40, 0x00, 0x2e, 0x00, 0x17, 0x75, 0x00, 0x07, 0xd0, 0x83, 0x04, 0xa0,
        0x00, 0x40, 0x08, 0x81, 0xef, 0x0a, 0x14, 0x75, 0x84, 0x2e, 0xb8, 0x04, 0x2a,
        0xb6, 0x04, 0x2c, 0xba, 0x04, 0x34, 0x34, 0x3d, 0x78, 0x78, 0x50, 0x86, 0xa7,
        0x00, 0x86, 0xc6, 0xc2, 0x10, 0x86, 0xe6, 0x40, 0xc0, 0x01, 0x00
    };
    static const double expected[] = {
        0.007321420201, -0.001718543239, -0.000362982724, -0.000011274621,
        0.001669948650, 0.013420337330, 0.004503536158, -0.005392347663
    };
    for (unsigned multi = 0; multi <= 1; ++multi) {
        config.required_flags = multi ? OOA_AC4_ASF_MULTICHANNEL : 0;
        ooa_ac4_reader* reader = create(config, OOA_OK);
        ooa_ac4_block b = {.struct_size = offsetof(ooa_ac4_block, channel_mode)};
        push(reader, packet, sizeof(packet), &b, OOA_UNSUPPORTED, 0);
        api.ac4_destroy(reader);

        config.required_flags |= OOA_AC4_ASF_SEVEN_CHANNELS;
        reader = create(config, OOA_OK);
        memset(&b, 0xa5, sizeof(b));
        b.struct_size = END_FIELD(ooa_ac4_block, channel_mode) - 1;
        push(reader, packet, sizeof(packet), &b, OOA_ABI_MISMATCH, 0);
        CHECK(api.ac4_finish(reader, &b) == OOA_ABI_MISMATCH);
        guard(&b, END_FIELD(ooa_ac4_block, channel_mode) - 1);
        b.struct_size = END_FIELD(ooa_ac4_block, channel_mode);
        push(reader, packet, sizeof(packet), &b, OOA_OK, sizeof(packet));
        guard(&b, END_FIELD(ooa_ac4_block, channel_mode));
        CHECK(b.channel_mode == 10 && b.channels == 8 && b.frames == 2048 && b.pcm);
        CHECK(!b.access_unit && !b.start_sample && !b.source_byte_offset);
        for (unsigned ch = 0; ch < b.channels; ++ch)
            CHECK(fabs(b.pcm[1500 * b.channels + ch] - expected[ch]) < 2e-8);
        CHECK(api.ac4_finish(reader, &b) == OOA_END);
        api.ac4_destroy(reader);
    }
}

static void direct_objects(ooa_ac4_config config) {
    /* ac4_objects_cli.frame(3, 0, index=3, dialnorm=95).
       Direct cosine sums and convolution at sample 1500, in object order. */
    static const uint8_t packet[] = {
        0xac, 0x40, 0x00, 0x2c, 0x80, 0x04, 0xf3, 0x10, 0x00, 0x01, 0x2b, 0x4e,
        0x33, 0x00, 0x60, 0x2c, 0x08, 0x00, 0x5f, 0x04, 0x00, 0xc8, 0x80, 0x20,
        0x3e, 0x0c, 0x8e, 0xf8, 0x32, 0x73, 0xe0, 0xc0, 0x00, 0x18, 0x61, 0x4f,
        0x58, 0x42, 0xeb, 0x80, 0x42, 0xab, 0x60, 0x42, 0xcb, 0xa0, 0x00, 0x20
    };
    static const double expected[] = {-0.017785771352, -0.007551824520, -0.008588279637};
    config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_ASF_MULTICHANNEL;
    create(config, OOA_INVALID_ARGUMENT);
    config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_ASF_SEVEN_CHANNELS;
    create(config, OOA_INVALID_ARGUMENT);
    config.required_flags = OOA_AC4_BIND_OAMD;
    create(config, OOA_INVALID_ARGUMENT);

    for (unsigned bind = 0; bind <= 1; ++bind) {
        config.required_flags = OOA_AC4_DIRECT_OBJECTS | (bind ? OOA_AC4_BIND_OAMD : 0);
        ooa_ac4_reader* reader = create(config, OOA_OK);
        ooa_ac4_block b = {.struct_size = sizeof(b)};
        push(reader, mono[0], sizeof(mono[0]), &b, OOA_UNSUPPORTED, 0);
        CHECK(api.ac4_reset(reader, epoch + 1) == OOA_OK);

        /* An undersized output must leave both the input and the pending
           AU available for a retry with the required prefix. */
        const uint32_t minimum = bind ? END_FIELD(ooa_ac4_block, object_updates)
                                      : END_FIELD(ooa_ac4_block, channel_mode);
        memset(&b, 0xa5, sizeof(b));
        b.struct_size = minimum - 1;
        push(reader, packet, sizeof(packet), &b, OOA_ABI_MISMATCH, 0);
        guard(&b, minimum - 1);
        b.struct_size = minimum;
        push(reader, packet, sizeof(packet), &b, OOA_NEED_INPUT, sizeof(packet));
        b.struct_size = minimum - 1;
        CHECK(api.ac4_finish(reader, &b) == OOA_ABI_MISMATCH);
        guard(&b, minimum - 1);
        b.struct_size = minimum;
        CHECK(api.ac4_finish(reader, &b) == OOA_OK);
        guard(&b, minimum);
        CHECK(b.written_size == minimum && b.channel_mode == OOA_AC4_OBJECT_SIGNALS);
        CHECK(b.epoch == epoch + 1 && !b.access_unit && !b.start_sample && !b.source_byte_offset);
        CHECK(b.source_bytes == sizeof(packet) && b.input_dialnorm_dbfs == -23.75 && b.lookahead_access_units == 1);
        CHECK(b.sample_rate == 48000 && b.frames == 1601 && b.channels == 3 && b.pcm);
        for (unsigned ch = 0; ch < b.channels; ++ch)
            CHECK(fabs(b.pcm[1500 * b.channels + ch] - expected[ch]) < 5e-8);
        if (bind) {
            CHECK(b.object_updates && b.object_update_count == b.channels);
            for (unsigned i = 0; i < b.channels; ++i) {
                const ooa_ac4_object_update* u = b.object_updates + i;
                CHECK(u->signal_index == i && u->active && !u->sample_offset && !u->ramp_samples);
                CHECK(u->gain == 1 && u->priority == 1 && fabs(u->x - 7. * i / 62) < 1e-12);
                CHECK(u->y == .5 && u->z == 0);
            }
        }
        CHECK(api.ac4_finish(reader, &b) == OOA_END);
        api.ac4_destroy(reader);
    }
}

#if OOA_ABI_MINOR >= 75
_Static_assert(OOA_CAP_AC4_DIRECT_QMF == 39 && OOA_AC4_DIRECT_QMF == 4096u,
               "ABI 1.75 direct object QMF identifiers");

static void direct_clock(ooa_ac4_config config) {
    /* ac4_objects_cli.frame(2, seq, dialnorm=100+seq) with
       timing(7, (seq, 1)), position(2, 12), position(3, 12).
       X[1]=8, X[2]=-/+4 after M/S. Probe both signals at each update
       using direct IMDCT sums, optional QMF analysis/synthesis and FIR. */
    static const struct {
        unsigned index, ticks, ahead, presentation;
        uint8_t frame[42];
        double imdct[4][2], qmf[4][2];
    } vectors[] = {
        {13, 10240, 1, 17,
         {0xac, 0x40, 0x00, 0x25, 0x80, 0x03, 0x73, 0x10, 0x00, 0x02, 0x56, 0x94, 0xcc, 0x01,
          0x80, 0x90, 0x18, 0x64, 0x04, 0x00, 0xce, 0x72, 0x02, 0x84, 0x64, 0xf2, 0x19, 0x93,
          0xc0, 0x00, 0x10, 0x30, 0x61, 0x03, 0x9c, 0x02, 0x05, 0x36, 0x00, 0x00, 0x20},
         {{-0.000003855418, -0.000010895093}, {0.000911758572, 0.004040679429},
          {0.000538670283, 0.003919156734}, {0.000171943684, 0.003756163875}},
         {{-0.000054723849, -0.000006535301}, {-0.000836993102, -0.003870211774},
          {-0.000374831667, -0.003604008816}, {0.000100388825, -0.003302465659}}},
        {8, 4004, 2, 18,
         {0xac, 0x40, 0x00, 0x26, 0x80, 0x06, 0x33, 0x10, 0x00, 0x00, 0x95, 0xa5, 0x19, 0x80,
          0x30, 0x12, 0x03, 0x00, 0x64, 0x04, 0x00, 0xce, 0x72, 0x02, 0x84, 0x64, 0xf2, 0x19,
          0x93, 0xc0, 0x00, 0x10, 0x38, 0x30, 0x81, 0xce, 0x01, 0x02, 0x9b, 0x00, 0x00, 0x20},
         {{-0.000005515754, -0.000014281666}, {0.000674881852, 0.010215188972},
          {-0.001626114370, 0.008727551501}, {-0.003699590317, 0.006540824962}},
         {{0.000616980006, 0.000058757386}, {0.000210127598, -0.008706478995},
          {0.003666153496, -0.006160215075}, {0.006968112786, -0.003362937295}}},
        {11, 2002, 3, 18,
         {0xac, 0x40, 0x00, 0x25, 0x80, 0x06, 0xf3, 0x10, 0x00, 0x01, 0x2b, 0x4a, 0x33, 0x00,
          0x60, 0x24, 0x05, 0x80, 0x64, 0x04, 0x00, 0xce, 0x72, 0x02, 0x84, 0x64, 0xf2, 0x19,
          0x93, 0xc0, 0x00, 0x0e, 0x30, 0x30, 0x87, 0x38, 0x04, 0x29, 0xb0, 0x00, 0x20},
         {{-0.000012836913, -0.000029143297}, {-0.004099183298, 0.016721225258},
          {-0.011314504599, 0.006603044549}, {-0.016779435672, -0.006789239828}},
         {{0.002516159372, 0.000230385502}, {0.009156329707, -0.010714911406},
          {0.020954808496, 0.000255627631}, {0.026877317508, 0.009693320554}}}
    };
    const int qmf = (config.required_flags & OOA_AC4_DIRECT_QMF) != 0;
    const int bind = (config.required_flags & OOA_AC4_BIND_OAMD) != 0;
    const unsigned skip = config.input_mode == OOA_ACCESS_UNIT ? 4 : 0;
    const uint32_t minimum = bind ? END_FIELD(ooa_ac4_block, object_updates)
                                  : END_FIELD(ooa_ac4_block, channel_mode);
    ooa_ac4_reader* reader = create(config, OOA_OK);
    for (unsigned i = 0; i < sizeof(vectors) / sizeof(*vectors); ++i) {
        if (i) CHECK(api.ac4_reset(reader, epoch + i) == OOA_OK);
        const unsigned index = vectors[i].index, ticks = vectors[i].ticks;
        const unsigned ahead = qmf ? vectors[i].ahead : (index != 13);
        const unsigned pres = vectors[i].presentation;
        const double (*expected)[2] = qmf ? vectors[i].qmf : vectors[i].imdct;
        const unsigned bytes = 4 + vectors[i].frame[3] - skip;
        ooa_ac4_block b = {.struct_size = minimum - 1};
        push(reader, vectors[i].frame + skip, bytes, &b, OOA_ABI_MISMATCH, 0);
        b.struct_size = minimum;
        for (unsigned n = 0; n < 4 + ahead; ++n) {
            if (n < 4) {
                uint8_t frame[sizeof(vectors[i].frame)];
                memcpy(frame, vectors[i].frame, sizeof(frame));
                frame[5] |= (uint8_t)(n << 4);
                frame[pres] += (uint8_t)n;
                frame[pres + 5] |= (uint8_t)(n << 3);
                push(reader, frame + skip, bytes, &b, n < ahead ? OOA_NEED_INPUT : OOA_OK, bytes);
                if (n < ahead) continue;
            } else {
                CHECK(api.ac4_finish(reader, &b) == OOA_OK);
            }
            const unsigned au = n - ahead, offset = 7 + 32 * au;
            CHECK(b.epoch == epoch + i && b.access_unit == au && b.sequence_counter == au);
            CHECK(b.source_bytes == bytes && b.source_byte_offset == au * bytes);
            CHECK(b.frame_rate_index == index && b.sample_rate == (index == 13 ? 44100u : 48000u));
            CHECK(b.lookahead_access_units == ahead && b.start_sample == au * ticks / 5);
            CHECK(b.frames == (au + 1) * ticks / 5 - au * ticks / 5 && b.input_dialnorm_dbfs == -25. - au / 4.);
            CHECK(b.channel_mode == OOA_AC4_OBJECT_SIGNALS && b.channels == 2 && b.pcm);
            if (bind) CHECK(b.object_update_count == 2 && b.object_updates);
            else if (b.struct_size == sizeof(b)) CHECK(!b.object_update_count && !b.object_updates);
#if OOA_ABI_MINOR >= 80
            if (api.abi_minor >= 80 && b.struct_size == sizeof(b))
                CHECK(b.written_size >= END_FIELD(ooa_ac4_block, object_zones) && !b.object_zones);
#endif
            for (unsigned ch = 0; ch < 2; ++ch) {
                CHECK(fabs(b.pcm[2 * offset + ch] - expected[au][ch]) < 5e-9);
                if (!bind) continue;
                const ooa_ac4_object_update* u = &b.object_updates[ch];
                CHECK(u->signal_index == ch && u->sample_offset == offset && u->ramp_samples == 512);
                CHECK(u->active && u->gain == 1 && fabs(u->x - (2. + ch) / 62) < 1e-12);
            }
            b.struct_size = sizeof(b);
        }
        CHECK(api.ac4_finish(reader, &b) == OOA_END);
    }
    api.ac4_destroy(reader);
}

static void direct_qmf(ooa_ac4_config config, unsigned asf, unsigned enabled) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_AC4_DIRECT_QMF};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    if (api.abi_minor < 75) {
        CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
        config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_DIRECT_QMF;
        create(config, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.required_flags = OOA_AC4_DIRECT_QMF;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
    const uint32_t invalid[] = {
        0, OOA_AC4_BIND_OAMD, OOA_AC4_ASF_MULTICHANNEL, OOA_AC4_AJOC_CORE,
        OOA_AC4_AJOC_ADAPTIVE_CORE, OOA_AC4_DIRECT_OBJECTS | OOA_AC4_AJOC_RATES,
        OOA_AC4_DIRECT_OBJECTS | OOA_AC4_AJOC_QIN_ORDER
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        config.required_flags = invalid[i] | OOA_AC4_DIRECT_QMF;
        create(config, OOA_INVALID_ARGUMENT);
    }
    for (unsigned bind = 0; bind <= 1; ++bind) {
        config.input_mode = bind ? OOA_ACCESS_UNIT : OOA_BYTE_STREAM;
        config.required_flags = OOA_AC4_DIRECT_OBJECTS | (bind ? OOA_AC4_BIND_OAMD : 0);
        if (asf) direct_clock(config);
        config.required_flags |= OOA_AC4_DIRECT_QMF;
        if (enabled) direct_clock(config);
        else create(config, OOA_UNSUPPORTED);
    }
}
#endif

static void ajoc_prefix(ooa_ac4_config config) {
    /* ac4_ajoc_cli.frame(3, 0, sample_offset=33). Six dry signals
       reconstructed from a 5.0 core, with one timed update per signal. */
    static const uint8_t packet[] = {
        0xac, 0x40, 0x00, 0x49, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x52, 0xe2,
        0xca, 0x80, 0x18, 0x3a, 0x60, 0x04, 0x00, 0x00, 0x6c, 0x01, 0x06, 0x10,
        0x81, 0xce, 0x01, 0x0a, 0xad, 0x8c, 0x26, 0x10, 0xb2, 0xe8, 0x10, 0xd0,
        0xd0, 0x42, 0x10, 0xdc, 0xc8, 0x1f, 0xa0, 0x03, 0xf0, 0xfa, 0x3e, 0x4f,
        0x8b, 0xe1, 0xfe, 0x3f, 0xff, 0xff, 0xf5, 0x93, 0x84, 0x82, 0x20, 0x3e,
        0x0c, 0x86, 0xf8, 0x32, 0x33, 0xe0, 0xc9, 0x2f, 0x83, 0x26, 0x3e, 0x0c,
        0x9e, 0xf8, 0x30, 0x00, 0x20
    };
    const unsigned objects = config.required_flags != OOA_AC4_AJOC_CORE;
    const uint32_t minimum = objects ? END_FIELD(ooa_ac4_block, object_updates)
                                     : END_FIELD(ooa_ac4_block, channel_mode);
    ooa_ac4_reader* reader = create(config, OOA_OK);
    ooa_ac4_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = minimum - 1;
    push(reader, packet, sizeof(packet), &b, OOA_ABI_MISMATCH, 0);
    guard(&b, minimum - 1);
    b.struct_size = minimum;
    push(reader, packet, sizeof(packet), &b, objects ? OOA_NEED_INPUT : OOA_OK, sizeof(packet));
    if (objects) {
        b.struct_size = minimum - 1;
        CHECK(api.ac4_finish(reader, &b) == OOA_ABI_MISMATCH);
        guard(&b, minimum - 1);
        b.struct_size = minimum;
        CHECK(api.ac4_finish(reader, &b) == OOA_OK);
    }
    guard(&b, minimum);
    CHECK(b.written_size == minimum && b.epoch == epoch && !b.access_unit && !b.source_byte_offset);
    CHECK(b.source_bytes == sizeof(packet) && !b.start_sample && b.frames == 2048 && b.pcm);
    CHECK(b.frame_rate_index == 13 && b.lookahead_access_units == objects);
    if (objects) {
        CHECK(b.channel_mode == OOA_AC4_OBJECT_SIGNALS && b.channels == 6);
        CHECK(b.object_updates && b.object_update_count == b.channels);
        for (unsigned i = 0; i < b.channels; ++i)
            CHECK(b.object_updates[i].signal_index == i && b.object_updates[i].sample_offset == 33);
    } else {
        CHECK(b.channel_mode == 3 && b.channels == 5);
    }
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);
}

/* First 5.1 AU of fixtures/ac4_wet.py. Probe before the next IMDCT
   block can affect synthesis. The last plane has only a wet send. */
static void wet_lfe(ooa_ac4_config config) {
    static const uint8_t packet[] = {
        0xac, 0x40, 0x00, 0x96, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x53, 0xe1,
        0x4a, 0x80, 0x18, 0x87, 0x60, 0x04, 0x00, 0x01, 0x06, 0x04, 0x40, 0xf7,
        0x80, 0x73, 0xe6, 0x3f, 0x9b, 0xbf, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xbb, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xbb, 0xff, 0xff, 0xba, 0x61,
        0xfc, 0xff, 0xdd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xdd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xfb, 0xbd, 0xa3, 0x20, 0xc1, 0x00, 0x32,
        0x00, 0x0c, 0x84, 0x10, 0x03, 0x21, 0xfe, 0x83, 0xfd, 0xc3, 0x73, 0xe0,
        0x9f, 0x34, 0x9c, 0x71, 0x14, 0x04, 0x91, 0x35, 0x0e, 0x02, 0x00, 0x90,
        0x1f, 0x06, 0x43, 0x7c, 0x19, 0x19, 0xf0, 0x60, 0x00, 0x20
    };
    static const double expected[] = {-0.0044657838345, -0.0000155169098, -0.0002739774521, 8.82929285e-9};
    config.required_flags = OOA_AC4_AJOC_WET;
    ooa_ac4_reader* reader = create(config, OOA_OK);
    ooa_ac4_block block = {.struct_size = sizeof(block)};
    push(reader, packet, 3, &block, OOA_NEED_INPUT, 3);
    push(reader, packet + 3, sizeof(packet) - 3, &block, OOA_NEED_INPUT, sizeof(packet) - 3);
    CHECK(api.ac4_finish(reader, &block) == OOA_OK);
    CHECK(block.channel_mode == OOA_AC4_OBJECT_SIGNALS_LFE_FIRST && block.channels == 4);
    CHECK(block.frames == 2048 && !block.start_sample && block.lookahead_access_units == 1);
    CHECK(block.object_update_count == 4 && block.object_updates && block.pcm);
    for (unsigned ch = 0; ch < block.channels; ++ch) {
        CHECK(block.object_updates[ch].signal_index == ch);
        CHECK(fabs(block.pcm[4 * 400 + ch] - expected[ch]) < 5e-10);
    }
    CHECK(block.object_updates[0].active && block.object_updates[0].gain == 1);
    CHECK(api.ac4_finish(reader, &block) == OOA_END);
    api.ac4_destroy(reader);
}

#if OOA_ABI_MINOR >= 68
static void ajoc_rates(ooa_ac4_config config, unsigned enabled) {
    /* ac4_ajoc_cli.frame(3, seq, index=11, objects=1, sample_offset=399).
       The three control frames have identical payloads and different clocks. */
    uint8_t packet[] = {
        0xac, 0x40, 0x00, 0x31, 0x80, 0x06, 0xf3, 0x10, 0x00, 0x01, 0x29, 0x70,
        0x25, 0x40, 0x0c, 0x10, 0x80, 0x60, 0x04, 0x00, 0x00, 0x3a, 0x01, 0x03,
        0x04, 0x21, 0xce, 0x01, 0x2a, 0xb6, 0x30, 0x4c, 0x25, 0x97, 0x40, 0x9a,
        0x1a, 0x08, 0x21, 0x37, 0x32, 0x05, 0x00, 0x1f, 0x87, 0xce, 0xf2, 0x60,
        0x80, 0xf8, 0x30, 0x00, 0x20
    };
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_AC4_AJOC_RATES};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    config.required_flags = OOA_AC4_AJOC_RATES;
    create(config, OOA_INVALID_ARGUMENT);
    config.required_flags |= OOA_AC4_AJOC_CORE;
    create(config, OOA_INVALID_ARGUMENT);
    const uint32_t modes[] = {OOA_AC4_AJOC_OBJECTS, OOA_AC4_AJOC_WET};
    for (unsigned i = 0; i < 2; ++i) {
        config.required_flags = modes[i] | OOA_AC4_AJOC_RATES;
        ooa_ac4_reader* reader = create(config, enabled ? OOA_OK : OOA_UNSUPPORTED);
        if (!enabled) continue;
        ooa_ac4_block b = {.struct_size = sizeof(b)};
        for (unsigned n = 0; n < 3; ++n) {
            packet[5] = (uint8_t)((n << 4) | 6);
            push(reader, packet, sizeof(packet), &b, OOA_NEED_INPUT, sizeof(packet));
        }
        for (unsigned n = 0; n < 3; ++n) {
            b.struct_size = END_FIELD(ooa_ac4_block, object_updates) - 1;
            CHECK(api.ac4_finish(reader, &b) == OOA_ABI_MISMATCH);
            b.struct_size = sizeof(b);
            CHECK(api.ac4_finish(reader, &b) == OOA_OK);
            CHECK(b.access_unit == n && b.source_byte_offset == n * sizeof(packet));
            CHECK(b.lookahead_access_units == 3 && b.start_sample == n * 400 && b.frames == 400 + (n == 2));
            CHECK(b.object_update_count == 1 && b.object_updates[0].sample_offset == 399);
            push(reader, packet, sizeof(packet), &b, OOA_INVALID_STATE, 0);
        }
        CHECK(api.ac4_finish(reader, &b) == OOA_END);
        api.ac4_destroy(reader);
        config.required_flags = modes[i];
        reader = create(config, OOA_OK);
        packet[5] = 6;
        push(reader, packet, sizeof(packet), &b, OOA_UNSUPPORTED, 0);
        api.ac4_destroy(reader);
    }
}
#endif

#if OOA_ABI_MINOR >= 73
_Static_assert(OOA_CAP_AC4_AJOC_ADAPTIVE_CORE == 37 && OOA_AC4_AJOC_ADAPTIVE_CORE == 1024u &&
               OOA_AC4_AJOC_QIN_ORDER == 2048u, "ABI 1.73 adaptive Core identifiers");
#endif

#if OOA_ABI_MINOR >= 72
static void ajoc_adaptive(ooa_ac4_config config, unsigned enabled, uint32_t feature, uint32_t mode, uint32_t option) {
    const int core = mode != OOA_AC4_AJOC_ADAPTIVE;
    /* fixtures/ac4_adaptive.py: packet(2, False, seq) for seq 0 and 1.
       The third row is the difference of the two dry signals. The second AU
       inherits downmix timing while retaining the upmix positions. */
    static const uint8_t head[] = {
        0xac, 0x40, 0x00, 0x38, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x52, 0x0f,
        0x0a, 0x54, 0x00, 0xc1, 0x40, 0x64, 0x04, 0x00, 0x00, 0x48, 0x10, 0xa1,
        0x08, 0x5d, 0x70, 0x08, 0x55, 0x6c, 0x73, 0x90, 0x14, 0x23, 0x27, 0x90,
        0xcc, 0x9e, 0x0e, 0x80, 0x0f, 0xdf, 0x7f, 0xff, 0xfe, 0xb3, 0x11, 0xfe,
        0xa4, 0x19, 0xfa, 0x29, 0xe7, 0xd8, 0xa7, 0x9f, 0x22, 0x9e, 0x00, 0x20
    };
    static const uint8_t tail[] = {
        0xac, 0x40, 0x00, 0x23, 0x80, 0x17, 0x53, 0x10, 0x00, 0x00, 0x52, 0x0f,
        0x0a, 0x14, 0x00, 0xc0, 0x98, 0x64, 0x04, 0x00, 0x00, 0x1e, 0x30, 0x81,
        0x0b, 0xad, 0x81, 0x0a, 0xad, 0x0e, 0x72, 0x0a, 0xcc, 0x1c, 0xab, 0x33,
        0x00, 0x00, 0x20
    };
    /* Direct IMDCT and QMF sums at sample 1500 of each AU. */
    static const double dry[][3] = {
        {-0.001549721482, -0.001137284497, -0.000412436985},
        {-0.000585878960, -0.000482941065, -0.000102937894}
    };
    /* ac4_ajoc_wet_cli.analyze/synthesize with X[1]=8, X[2]=-4, then
       half those levels. Pass the analysis bands directly to synthesis.
       Samples 0, 1500 and 2047 span alignment and the closing half-window. */
    static const double downmix[][3][2] = {
        {{-0.000060723414, -0.000049094480}, {-0.001548209577, -0.001136175008}, {-0.002765555866, 0.001380632631}},
        {{-0.002759027528, 0.001381605980}, {-0.000585307367, -0.000482469914}, {-0.001382022048, 0.000690954272}}
    };
    /* packet(4, True, 0, index=11, wet=True). After QMF, all-pass
       convolution and FIR resampling, sample 399 in LFE, 3+wet, 4, 1, 2,
       wet-only order. */
    static const uint8_t wet[] = {
        0xac, 0x40, 0x00, 0x55, 0x80, 0x06, 0xf3, 0x10, 0x00, 0x01, 0x29, 0x8f,
        0x89, 0x2a, 0x00, 0x61, 0x14, 0x64, 0x04, 0x00, 0x00, 0x82, 0x11, 0x0f,
        0x78, 0x20, 0xa0, 0x84, 0xba, 0xe0, 0x12, 0xab, 0x61, 0x05, 0x04, 0x25,
        0x97, 0x40, 0x9a, 0x1a, 0x1c, 0xe4, 0x05, 0x21, 0x19, 0x3c, 0x86, 0x64,
        0xf2, 0x21, 0x93, 0xc8, 0xa6, 0x4f, 0x0f, 0xe8, 0x00, 0xfc, 0x7e, 0x8f,
        0x93, 0xe2, 0xf8, 0x7f, 0xa9, 0xff, 0xfa, 0x91, 0x07, 0xc5, 0xea, 0x41,
        0x93, 0xf4, 0x53, 0xcf, 0xb1, 0x4f, 0x3e, 0x45, 0x3c, 0xf7, 0x14, 0xf3,
        0xd4, 0x53, 0xc0, 0x00, 0x20
    };
    static const double resampled[] = {
        -0.066307946632, -0.034295601669, 0.004146593919, -0.016592622208, 0.008295549107, -0.001117462524
    };
    /* F=384. Direct QMF sums followed by ac4_rate_cli.filtered_at at
       m*960/1001 for m=7 and 399. LFE, then Q_in tracks 3, 4, 1, 2. */
    static const double qin[][5] = {
        {-0.001837789467, 0.006372430916, 0.001019920274, 0.001373018076, 0.001142777737},
        {-0.066307946632, -0.033145770738, 0.004142548573, -0.016576434777, 0.008287456187}
    };
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = feature};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.required_flags = mode;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);

    ooa_ac4_block b = {.struct_size = sizeof(b)};
    const uint32_t legacy[] = {
        OOA_AC4_ASF_MULTICHANNEL, OOA_AC4_ASF_SEVEN_CHANNELS, OOA_AC4_DIRECT_OBJECTS,
        OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD, OOA_AC4_AJOC_CORE, OOA_AC4_AJOC_OBJECTS,
        OOA_AC4_AJOC_WET, OOA_AC4_AJOC_OBJECTS | OOA_AC4_AJOC_RATES, OOA_AC4_AJOC_WET | OOA_AC4_AJOC_RATES
    };
    for (unsigned i = 0; i < sizeof(legacy) / sizeof(*legacy); ++i) {
        config.required_flags = legacy[i] | mode;
        create(config, OOA_INVALID_ARGUMENT);
        if (core) {
            config.required_flags = legacy[i] | option;
            create(config, OOA_INVALID_ARGUMENT);
            continue;
        }
        if (!enabled) continue;
        config.required_flags = legacy[i];
        ooa_ac4_reader* prior = create(config, OOA_OK);
        push(prior, head, sizeof(head), &b, OOA_UNSUPPORTED, 0);
        api.ac4_destroy(prior);
    }

    if (core) {
        config.required_flags = option;
        create(config, OOA_INVALID_ARGUMENT);
        config.required_flags = OOA_AC4_AJOC_ADAPTIVE | option;
        create(config, OOA_INVALID_ARGUMENT);
        config.required_flags = OOA_AC4_AJOC_ADAPTIVE | mode;
        create(config, OOA_INVALID_ARGUMENT);
        config.required_flags = OOA_AC4_AJOC_RATES | mode;
        create(config, OOA_INVALID_ARGUMENT);
    }
    config.required_flags = mode;
    if (!enabled) {
        create(config, OOA_UNSUPPORTED);
        config.required_flags |= option;
        create(config, OOA_UNSUPPORTED);
        return;
    }
    ooa_ac4_reader* reader = create(config, OOA_OK);
    push(reader, wet, sizeof(wet), &b, OOA_UNSUPPORTED, 0);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.ac4_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED && d.stage == OOA_STAGE_BASE);
    CHECK(api.ac4_reset(reader, epoch + 1) == OOA_OK);

    const uint32_t minimum = END_FIELD(ooa_ac4_block, object_updates);
    b.struct_size = minimum - 1;
    push(reader, head, sizeof(head), &b, OOA_ABI_MISMATCH, 0);
    b.struct_size = minimum;
    push(reader, head, sizeof(head), &b, OOA_NEED_INPUT, sizeof(head));
    push(reader, tail, sizeof(tail), &b, OOA_OK, sizeof(tail));
    for (unsigned au = 0; au < 2; ++au) {
        if (au) {
            b.struct_size = minimum - 1;
            CHECK(api.ac4_finish(reader, &b) == OOA_ABI_MISMATCH);
            b.struct_size = minimum;
            CHECK(api.ac4_finish(reader, &b) == OOA_OK);
        }
        CHECK(b.written_size == minimum && b.epoch == epoch + 1 && b.access_unit == au);
        CHECK(b.source_byte_offset == au * sizeof(head) && b.source_bytes == (au ? sizeof(tail) : sizeof(head)));
        CHECK(b.frame_rate_index == 13 && b.sequence_counter == au && b.independent == !au);
        CHECK(b.frames == 2048 && b.start_sample == au * 2048 && b.lookahead_access_units == 1);
        CHECK(b.channel_mode == OOA_AC4_OBJECT_SIGNALS && b.channels == (core ? 2u : 3u) && b.pcm);
        CHECK(b.object_updates && b.object_update_count == b.channels);
        for (unsigned ch = 0; ch < b.channels; ++ch) {
            const ooa_ac4_object_update* u = &b.object_updates[ch];
            CHECK(u->signal_index == ch && u->active && u->gain == 1);
            if (core) {
                CHECK(u->sample_offset == 7 + 32 * au && u->ramp_samples == 512);
                CHECK(fabs(u->x - (2. + ch) / 62) < 1e-12 && fabs(u->y - 12. / 62) < 1e-12);
                CHECK(fabs(b.pcm[ch] - downmix[au][0][ch]) < 2e-9);
                CHECK(fabs(b.pcm[1500 * b.channels + ch] - downmix[au][1][ch]) < 2e-9);
                CHECK(fabs(b.pcm[2047 * b.channels + ch] - downmix[au][2][ch]) < 2e-9);
            } else {
                CHECK(u->sample_offset == (au ? 39u : 53u) && u->ramp_samples == (au ? 512u : 1536u));
                CHECK(fabs(u->x - (62. - ch) / 62) < 1e-12 && fabs(u->y - 34. / 62) < 1e-12);
                CHECK(fabs(b.pcm[1500 * b.channels + ch] - dry[au][ch]) < 2e-9);
            }
        }
    }
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);

    if (core) {
        /* packet(2, False, 0, index=3) differs from head only in its TOC.
           A single pair at 29.97 fps needs no additional reader flags. */
        static const uint8_t toc[] = {0x04, 0xf3, 0x10, 0x00, 0x01, 0x29, 0x07, 0x85, 0x2a, 0x00, 0x60, 0xa0};
        uint8_t pair[sizeof(head)];
        memcpy(pair, head, sizeof(pair));
        memcpy(pair + 5, toc, sizeof(toc));
        reader = create(config, OOA_OK);
        push(reader, pair, sizeof(pair), &b, OOA_NEED_INPUT, sizeof(pair));
        CHECK(api.ac4_finish(reader, &b) == OOA_OK);
        CHECK(b.frame_rate_index == 3 && b.lookahead_access_units == 1 && b.frames == 1601);
        CHECK(b.channels == 2 && b.pcm && b.object_update_count == 2 && b.object_updates);
        CHECK(b.object_updates[0].sample_offset == 7 && b.object_updates[1].sample_offset == 7);
        CHECK(fabs(b.pcm[2 * 777] - 0.003926376074) < 2e-9);
        CHECK(fabs(b.pcm[2 * 777 + 1] + 0.001619561069) < 2e-9);
        CHECK(api.ac4_finish(reader, &b) == OOA_END);
        api.ac4_destroy(reader);
    }

    config.required_flags |= option;
    config.input_mode = OOA_ACCESS_UNIT;
    reader = create(config, OOA_OK);
    push(reader, wet + 4, sizeof(wet) - 4, &b, OOA_NEED_INPUT, sizeof(wet) - 4);
    CHECK(api.ac4_finish(reader, &b) == OOA_OK);
    CHECK(b.frame_rate_index == 11 && b.lookahead_access_units == 3 && b.source_bytes == sizeof(wet) - 4);
    CHECK(b.sample_rate == 48000 && b.frames == 400 && b.start_sample == 0 && b.input_dialnorm_dbfs == -25);
    CHECK(b.channel_mode == OOA_AC4_OBJECT_SIGNALS_LFE_FIRST && b.channels == (core ? 5u : 6u) && b.pcm);
    CHECK(b.object_updates && b.object_update_count == b.channels);
    for (unsigned ch = 0; ch < b.channels; ++ch) {
        const ooa_ac4_object_update* u = &b.object_updates[ch];
        CHECK(u->signal_index == ch && u->active && u->gain == 1);
        if (core) {
            CHECK(u->sample_offset == 7 && u->ramp_samples == 512);
            if (ch) CHECK(fabs(u->x - (1. + ch) / 62) < 1e-12 && fabs(u->y - 12. / 62) < 1e-12);
            CHECK(fabs(b.pcm[7 * b.channels + ch] - qin[0][ch]) < 1e-8);
            CHECK(fabs(b.pcm[399 * b.channels + ch] - qin[1][ch]) < 1e-8);
        } else {
            CHECK(u->sample_offset == 53);
            CHECK(fabs(b.pcm[399 * b.channels + ch] - resampled[ch]) < 1e-8);
        }
    }
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 80
_Static_assert(OOA_CAP_AC4_OAMD_ZONES == 46 && OOA_AC4_BIND_ZONES == 8192u,
               "ABI 1.80 OAMD zone identifiers");

/* Table 103 flags 111 with mask 5 place the front-left point on Ls.
   Flags 001 with mask 4 restrict the rear-centre point to the screen. */
static void zone_point(const ooa_ac4_block* b, unsigned signal, unsigned offset, unsigned mask) {
    CHECK(b->object_updates && b->object_zones && signal < b->object_update_count);
    const ooa_ac4_object_update* u = b->object_updates + signal;
    const ooa_ac4_zone* z = b->object_zones + signal;
    const unsigned surround = mask == OOA_ZONE_SURROUND_ONLY;
    CHECK(u->signal_index == signal && u->active && u->gain == 1 && u->sample_offset == offset);
    CHECK(u->x == (surround ? 0 : .5) && u->y == (surround ? 0 : 1) && u->z == 1);
    CHECK(z->zone_mask == mask && z->elevation == !surround && z->snap == surround);
    double gains[6] = {-1, -1, -1, -1, -1, -1};
    CHECK(api.ac4_point_gains(OOA_5_1, u, z, gains, 6) == OOA_OK);
    for (unsigned i = 0; i < 6; ++i) CHECK(gains[i] == (i == (surround ? 4u : 2u)));
}

/* Dependent AU 1 with two signals and no metadata updates. */
static const uint8_t no_updates[] = {
    0xac, 0x40, 0x00, 0x1f, 0x80, 0x14, 0xd3, 0x10, 0x00, 0x00, 0x2a, 0x4a, 0x13,
    0x00, 0x60, 0x08, 0x06, 0x00, 0x60, 0x04, 0x00, 0x73, 0x80, 0x00, 0x10, 0x30,
    0x61, 0x03, 0x9c, 0x02, 0x05, 0x36, 0x00, 0x00, 0x20
};

static void direct_pair(const ooa_ac4_block* b) {
    CHECK(b->channels == 2 && b->frames == 1601 && b->pcm && b->object_update_count == 4);
    /* Direct IMDCT and FIR at sample 1500, using X[1]=8 and X[2]=-/+4. */
    CHECK(fabs(b->pcm[3000] - 0.003855030371) < 5e-9 && fabs(b->pcm[3001] - 0.005342461343) < 5e-9);
}

static void direct_zones(ooa_ac4_config config) {
    /* ac4_objects_cli.frame(2, seq, index=3). AU 0 has two points at 7,
       then a zone reset and a reuse at 39. AU 1 has zero updates. */
    static const uint8_t head[] = {
        0xac, 0x40, 0x00, 0x2a, 0x80, 0x04, 0xf3, 0x10, 0x00, 0x01, 0x2b, 0x4a, 0x33,
        0x00, 0x60, 0x34, 0x06, 0x00, 0x60, 0x04, 0x00, 0x73, 0xa0, 0x10, 0x44, 0x00,
        0x3e, 0xf6, 0x55, 0x2f, 0xfd, 0xf1, 0x93, 0x00, 0x00, 0x10, 0x30, 0x61, 0x03,
        0x9c, 0x02, 0x05, 0x36, 0x00, 0x00, 0x20
    };
    ooa_ac4_block b = {.struct_size = sizeof(b)};
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD;
    ooa_ac4_reader* reader = create(config, OOA_OK);
    push(reader, head, sizeof(head), &b, OOA_UNSUPPORTED, 0);
    CHECK(api.ac4_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED && d.stage == OOA_STAGE_OAMD);
    api.ac4_destroy(reader);

    config.required_flags |= OOA_AC4_BIND_ZONES;
    reader = create(config, OOA_OK);
    uint8_t reserved[sizeof(head)];
    memcpy(reserved, head, sizeof(head));
    reserved[5] |= 0x10; /* Sequence 1. */
    reserved[27] |= 8;   /* First mask 101 -> 111. */
    push(reader, head, sizeof(head), &b, OOA_NEED_INPUT, sizeof(head));
    push(reader, reserved, sizeof(reserved), &b, OOA_UNSUPPORTED, 0);
    CHECK(api.ac4_finish(reader, &b) == OOA_UNSUPPORTED);
    CHECK(api.ac4_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED && d.stage == OOA_STAGE_OAMD);
    CHECK(d.epoch == epoch && d.au_known && d.access_unit == 1 && d.byte_known && d.source_byte_offset == sizeof(head));
    CHECK(api.ac4_reset(reader, epoch + 1) == OOA_OK);
    CHECK(api.ac4_diagnostic(reader, &d) == OOA_OK && d.status == OOA_OK);

    const uint32_t minimum = END_FIELD(ooa_ac4_block, object_zones);
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_ac4_block, object_updates);
    push(reader, head, sizeof(head), &b, OOA_ABI_MISMATCH, 0);
    guard(&b, END_FIELD(ooa_ac4_block, object_updates));
    b.struct_size = minimum;
    push(reader, head, sizeof(head), &b, OOA_NEED_INPUT, sizeof(head));
    b.struct_size = minimum - 1;
    push(reader, no_updates, sizeof(no_updates), &b, OOA_ABI_MISMATCH, 0);
    guard(&b, minimum - 1);
    b.struct_size = minimum;
    push(reader, no_updates, sizeof(no_updates), &b, OOA_OK, sizeof(no_updates));
    guard(&b, minimum);
    CHECK(b.written_size == minimum && b.epoch == epoch + 1 && !b.access_unit && !b.start_sample);
    direct_pair(&b);
    zone_point(&b, 0, 7, OOA_ZONE_SURROUND_ONLY);
    zone_point(&b, 1, 7, OOA_ZONE_SCREEN_ONLY);
    CHECK(b.object_updates[2].signal_index == 0 && b.object_updates[2].sample_offset == 39);
    CHECK(b.object_updates[3].signal_index == 1 && b.object_updates[3].sample_offset == 39);
    CHECK(b.object_zones[3].zone_mask == OOA_ZONE_SCREEN_ONLY && !b.object_zones[3].snap);
    ooa_ac4_zone reset = b.object_zones[2];
    CHECK(reset.zone_mask == OOA_ZONE_ALL && reset.elevation && !reset.snap);
    double gains[8];
    CHECK(api.ac4_point_gains(OOA_5_1_2_TOP_FRONT, b.object_updates + 2, &reset, gains, 8) == OOA_OK);
    CHECK(gains[6] == 1 && gains[0] == 0);
    reset.elevation = 0;
    CHECK(api.ac4_point_gains(OOA_5_1_2_TOP_FRONT, b.object_updates + 2, &reset, gains, 8) == OOA_OK);
    CHECK(gains[6] == 0 && gains[0] == 1);
    CHECK(api.ac4_finish(reader, &b) == OOA_OK);
    CHECK(b.access_unit == 1 && b.start_sample == 1601 && b.source_byte_offset == sizeof(head));
    CHECK(b.frames == 1602 && !b.object_update_count && !b.object_updates && !b.object_zones);
    guard(&b, minimum);
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);
}

static void ajoc_zones(ooa_ac4_config config, unsigned enabled) {
    /* ac4_ajoc_cli.frame(3, 0, objects=1) and fixtures/ac4_adaptive.packet(1, True, 0).
       With LFE, only the downmix uses the screen point at 7. The upmix
       carries both points at 53. Each clock includes the LFE update. */
    static const uint8_t fixed[] = {
        0xac, 0x40, 0x00, 0x32, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x52, 0xe0, 0x4a,
        0x80, 0x18, 0x23, 0x60, 0x04, 0x00, 0x00, 0x3e, 0x01, 0x06, 0x10, 0x81, 0xce,
        0x01, 0x0a, 0xad, 0x8c, 0x26, 0x10, 0xb2, 0xe8, 0x10, 0xd0, 0xd0, 0x42, 0x10,
        0xdc, 0xc8, 0x14, 0x00, 0x7e, 0x1f, 0x39, 0xc8, 0x0a, 0x00, 0x1f, 0x7b, 0x00,
        0x00, 0x20
    };
    static const uint8_t adaptive[] = {
        0xac, 0x40, 0x00, 0x32, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x53, 0x07, 0x06,
        0x54, 0x00, 0xc1, 0x10, 0x64, 0x04, 0x00, 0x00, 0x3c, 0x08, 0x81, 0xef, 0x04,
        0x21, 0x0b, 0xae, 0x0e, 0x72, 0x02, 0x97, 0xfe, 0xf8, 0xc8, 0x34, 0x00, 0x7f,
        0xff, 0xeb, 0x31, 0x3d, 0x48, 0x32, 0x40, 0x03, 0xef, 0x65, 0xff, 0xbe, 0x32,
        0x00, 0x20
    };
    const uint32_t modes[] = {OOA_AC4_AJOC_OBJECTS, OOA_AC4_AJOC_WET, OOA_AC4_AJOC_ADAPTIVE,
                              OOA_AC4_AJOC_ADAPTIVE_CORE};
    for (unsigned i = 0; i < sizeof(modes) / sizeof(*modes); ++i) {
        const int core = modes[i] == OOA_AC4_AJOC_ADAPTIVE_CORE;
        const int lfe = core || modes[i] == OOA_AC4_AJOC_ADAPTIVE;
        const unsigned size = lfe ? sizeof(adaptive) : sizeof(fixed);
        config.required_flags = modes[i] | OOA_AC4_BIND_ZONES;
        ooa_ac4_reader* reader = create(config, enabled ? OOA_OK : OOA_UNSUPPORTED);
        if (!enabled) continue;
        ooa_ac4_block b = {.struct_size = sizeof(b)};
        push(reader, lfe ? adaptive : fixed, size, &b, OOA_NEED_INPUT, size);
        b.struct_size = END_FIELD(ooa_ac4_block, object_zones) - 1;
        CHECK(api.ac4_finish(reader, &b) == OOA_ABI_MISMATCH);
        b.struct_size = sizeof(b);
        CHECK(api.ac4_finish(reader, &b) == OOA_OK);
        CHECK(b.channel_mode == (lfe ? OOA_AC4_OBJECT_SIGNALS_LFE_FIRST : OOA_AC4_OBJECT_SIGNALS));
        CHECK(b.object_update_count == b.channels);
#if OOA_ABI_MINOR >= 82
        if (api.abi_minor >= 82) CHECK(!b.object_divergence);
#endif
        if (core) {
            CHECK(b.channels == 2);
            zone_point(&b, 1, 7, OOA_ZONE_SCREEN_ONLY);
        } else if (lfe) {
            CHECK(b.channels == 3);
            zone_point(&b, 1, 53, OOA_ZONE_SURROUND_ONLY);
            zone_point(&b, 2, 53, OOA_ZONE_SCREEN_ONLY);
        } else {
            CHECK(b.channels == 1);
            zone_point(&b, 0, 7, OOA_ZONE_SURROUND_ONLY);
        }
        CHECK(api.ac4_finish(reader, &b) == OOA_END);
        api.ac4_destroy(reader);
    }
}

static void zone_modes(ooa_ac4_config config, unsigned asf, unsigned objects) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_OAMD_ZONES};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD | OOA_AC4_BIND_ZONES;
    if (api.abi_minor < 80) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(config, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.written_size >= END_FIELD(ooa_api_v1, ac4_point_gains) && api.ac4_point_gains);
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == asf);
    q.required_flags = OOA_AC4_BIND_ZONES;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!asf) create(config, OOA_UNSUPPORTED);
    const uint32_t invalid[] = {0, OOA_AC4_DIRECT_OBJECTS, OOA_AC4_BIND_OAMD, OOA_AC4_AJOC_CORE};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        config.required_flags = invalid[i] | OOA_AC4_BIND_ZONES;
        create(config, OOA_INVALID_ARGUMENT);
    }
    ajoc_zones(config, objects);
    ooa_ac4_object_update u = {.active = 1, .gain = .25, .x = .5};
    ooa_ac4_zone z = {.zone_mask = OOA_ZONE_SURROUND_ONLY, .elevation = 1};
    double gains[7];
    CHECK(api.ac4_point_gains(OOA_5_1, &u, &z, gains, 6) == (asf ? OOA_OK : OOA_UNSUPPORTED));
    if (!asf) return;
    /* All nine named layouts are available even in an ASF-only SDK. */
    const unsigned widths[] = {2, 6, 8, 8, 10, 8, 10, 12, 16};
    for (unsigned i = 0; i < sizeof(widths) / sizeof(*widths); ++i) {
        double bus[16], power = 0;
        CHECK(api.ac4_point_gains(OOA_STEREO + i, &u, &z, bus, widths[i]) == OOA_OK);
        for (unsigned c = 0; c < widths[i]; ++c) power += bus[c] * bus[c];
        CHECK(fabs(power - .0625) < 1e-14);
        if (widths[i] > 2) CHECK(bus[3] == 0);
    }
    /* Halfway between Ls and Rs, snap breaks the tie in output order. */
    CHECK(fabs(gains[4] - .25 / sqrt(2.)) < 1e-14 && fabs(gains[5] - gains[4]) < 1e-14);
    z.snap = 1;
    CHECK(api.ac4_point_gains(OOA_5_1, &u, &z, gains, 6) == OOA_OK);
    CHECK(gains[4] == .25 && gains[5] == 0);
    /* Encoded Z is in 1/75 steps. Exercise the exact L/Tfl tie
       through the floating-point host entry as well. */
    double bus[10];
    ooa_ac4_zone all = {.snap = 1, .elevation = 1};
    ooa_ac4_object_update point = {.active = 1, .gain = .25, .z = .5};
    CHECK(api.ac4_point_gains(OOA_5_1_4, &point, &all, bus, 10) == OOA_OK);
    CHECK(bus[0] == .25 && bus[6] == 0);
    point.z += 1e-12;
    CHECK(api.ac4_point_gains(OOA_5_1_4, &point, &all, bus, 10) == OOA_OK);
    CHECK(bus[0] == 0 && bus[6] == .25);
    all.elevation = 0;
    CHECK(api.ac4_point_gains(OOA_5_1_4, &point, &all, bus, 10) == OOA_OK);
    CHECK(bus[0] == .25 && bus[6] == 0);
    u.active = 0;
    CHECK(api.ac4_point_gains(OOA_5_1, &u, &z, gains, 6) == OOA_OK);
    for (unsigned i = 0; i < 6; ++i) CHECK(gains[i] == 0);
    CHECK(api.ac4_point_gains(OOA_5_1, &u, &z, gains, 5) == OOA_INVALID_ARGUMENT);
    CHECK(api.ac4_point_gains(OOA_5_1, &u, &z, gains, 7) == OOA_INVALID_ARGUMENT);
    CHECK(api.ac4_point_gains(OOA_5_1, &u, NULL, gains, 6) == OOA_INVALID_ARGUMENT);
    z.zone_mask = 7;
    CHECK(api.ac4_point_gains(OOA_5_1, &u, &z, gains, 6) == OOA_INVALID_ARGUMENT);
    direct_zones(config);
}
#endif

#if OOA_ABI_MINOR >= 82
_Static_assert(OOA_CAP_AC4_OAMD_DIVERGENCE == 48 && OOA_AC4_BIND_DIVERGENCE == 16384u,
               "ABI 1.82 OAMD divergence identifiers");

static void direct_divergence(ooa_ac4_config config) {
    /* Same spectra as direct_zones. At sample 7 the centre and screen-only
       points carry table index 3 and long code 37. At 39 they respectively
       reuse divergence (mode 01) and reset the other properties. */
    static const uint8_t head[] = {
        0xac, 0x40, 0x00, 0x2d, 0x80, 0x04, 0xf3, 0x10, 0x00, 0x01, 0x2b, 0x4a, 0x33,
        0x00, 0x60, 0x40, 0x06, 0x00, 0x60, 0x04, 0x00, 0x73, 0xa0, 0x00, 0x45, 0xf0,
        0x20, 0x21, 0x06, 0x58, 0x84, 0xbf, 0xf7, 0xc6, 0x22, 0x94, 0xb2, 0x00, 0x10,
        0x30, 0x61, 0x03, 0x9c, 0x02, 0x05, 0x36, 0x00, 0x00, 0x20
    };
    ooa_ac4_block b = {.struct_size = sizeof(b)};
    ooa_ac4_reader* reader = create(config, OOA_OK);
    push(reader, head, sizeof(head), &b, OOA_UNSUPPORTED, 0);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.ac4_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED && d.stage == OOA_STAGE_OAMD);
    api.ac4_destroy(reader);

    config.required_flags |= OOA_AC4_BIND_DIVERGENCE;
    reader = create(config, OOA_OK);
    const uint32_t old = END_FIELD(ooa_ac4_block, object_zones);
    const uint32_t minimum = END_FIELD(ooa_ac4_block, object_divergence);
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = old;
    push(reader, head, sizeof(head), &b, OOA_ABI_MISMATCH, 0);
    guard(&b, old);
    b.struct_size = minimum;
    push(reader, head, sizeof(head), &b, OOA_NEED_INPUT, sizeof(head));
    b.struct_size = minimum - 1;
    push(reader, no_updates, sizeof(no_updates), &b, OOA_ABI_MISMATCH, 0);
    b.struct_size = minimum;
    push(reader, no_updates, sizeof(no_updates), &b, OOA_OK, sizeof(no_updates));
    CHECK(b.written_size == minimum && b.epoch == epoch && !b.access_unit && !b.start_sample);
    direct_pair(&b);
    CHECK(b.object_updates && b.object_zones && b.object_divergence);
    const double values[] = {1, .825506, 1, 0};
    for (unsigned i = 0; i < 4; ++i) {
        const ooa_ac4_object_update* u = b.object_updates + i;
        const ooa_ac4_zone* z = b.object_zones + i;
        CHECK(u->sample_offset == (i < 2 ? 7u : 39u) && u->signal_index == i % 2);
        CHECK(z->zone_mask == (i % 2 ? OOA_ZONE_SCREEN_ONLY : OOA_ZONE_ALL));
        CHECK(b.object_divergence[i] == values[i]);
        double gains[6];
        CHECK(api.ac4_divergence_gains(OOA_5_1, u, z, b.object_divergence[i], gains, 6) == OOA_OK);
        /* Equal-power L/C and C/R pairs overlap at C before normalization. */
        const double angle = values[i] * acos(-1.) / 2;
        const double side = sin(angle), centre = 2 * cos(angle);
        const double norm = sqrt(2 * side * side + centre * centre);
        for (unsigned ch = 0; ch < 6; ++ch)
            CHECK(fabs(gains[ch] - (ch < 2 ? side : ch == 2 ? centre : 0) / norm) < 1e-14);
    }
    b.struct_size = old;
    CHECK(api.ac4_finish(reader, &b) == OOA_ABI_MISMATCH);
    b.struct_size = minimum;
    CHECK(api.ac4_finish(reader, &b) == OOA_OK && b.access_unit == 1 && b.start_sample == 1601);
    CHECK(!b.object_update_count && !b.object_divergence);
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);
}

static void divergence_modes(ooa_ac4_config config, unsigned asf) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_OAMD_DIVERGENCE};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    const uint32_t direct = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD;
    config.required_flags = direct | OOA_AC4_BIND_ZONES | OOA_AC4_BIND_DIVERGENCE;
    if (api.abi_minor < 82) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(config, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.written_size >= END_FIELD(ooa_api_v1, ac4_divergence_gains) && api.ac4_divergence_gains);
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == asf);
    q.required_flags = OOA_AC4_BIND_DIVERGENCE;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!asf) create(config, OOA_UNSUPPORTED);
    config.required_flags = direct | OOA_AC4_BIND_DIVERGENCE;
    create(config, OOA_INVALID_ARGUMENT);
    ooa_ac4_object_update u = {.active = 1, .gain = .25, .x = .375};
    ooa_ac4_zone z = {.zone_mask = OOA_ZONE_ALL, .elevation = 1};
    double gains[6];
    CHECK(api.ac4_divergence_gains(OOA_5_1, &u, &z, 1, gains, 6) == (asf ? OOA_OK : OOA_UNSUPPORTED));
    if (!asf) return;
    /* At x=3/8 the wall limits separation to 3/4. One point sits on
       L, the other halfway between C and R. */
    const double wall[6] = {.25 / sqrt(2.), .125, .125};
    for (unsigned i = 0; i < 6; ++i) CHECK(fabs(gains[i] - wall[i]) < 1e-14);
    u.x = .5;
    z.snap = 1;
    CHECK(api.ac4_divergence_gains(OOA_5_1, &u, &z, 1, gains, 6) == OOA_OK);
    for (unsigned i = 0; i < 6; ++i) CHECK(gains[i] == (i == 2 ? .25 : 0));
    const double invalid[] = {-.01, 1.01, NAN};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i)
        CHECK(api.ac4_divergence_gains(OOA_5_1, &u, &z, invalid[i], gains, 6) == OOA_INVALID_ARGUMENT);
    CHECK(api.ac4_divergence_gains(OOA_5_1, &u, &z, 1, gains, 5) == OOA_INVALID_ARGUMENT);
    CHECK(api.ac4_divergence_gains(OOA_5_1, &u, NULL, 1, gains, 6) == OOA_INVALID_ARGUMENT);
    config.required_flags = direct | OOA_AC4_BIND_ZONES;
    direct_divergence(config);
}
#endif

#if OOA_ABI_MINOR >= 83
_Static_assert(OOA_CAP_AC4_AJOC_GROUP_TIMING == 50, "ABI 1.83 A-JOC group timing identifier");

static void ajoc_group_timing(ooa_ac4_config config, unsigned objects) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_AJOC_GROUP_TIMING};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    if (api.abi_minor < 83) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == objects);
    q.required_flags = OOA_AC4_AJOC_OBJECTS;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!objects) return;

    /* ac4_group_timing.py, static downmix. The group supplies both
       update times for the three reconstructed signals. */
    static const uint8_t packet[] = {
        0xac, 0x40, 0x00, 0x46, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x56, 0xd1,
        0x4c, 0xc0, 0x18, 0x05, 0x06, 0x00, 0x60, 0x04, 0x00, 0xa2, 0x74, 0xa0,
        0x00, 0xd0, 0x00, 0x58, 0x01, 0x06, 0x10, 0x81, 0xce, 0x01, 0x0a, 0xad,
        0x8c, 0x26, 0x10, 0xb2, 0xe8, 0x10, 0xd0, 0xd0, 0x42, 0x10, 0xdc, 0xc8,
        0x1d, 0x00, 0x1f, 0x87, 0xd1, 0xf2, 0x7f, 0xfc, 0x1c, 0x62, 0x9e, 0x53,
        0x20, 0x18, 0xa2, 0x9e, 0x53, 0x20, 0x15, 0xa2, 0x9e, 0x53, 0x20, 0x00,
        0x00, 0x20
    };
    config.required_flags = OOA_AC4_AJOC_OBJECTS;
    ooa_ac4_reader* reader = create(config, OOA_OK);
    ooa_ac4_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_ac4_block, object_updates);
    push(reader, packet, sizeof(packet), &b, OOA_NEED_INPUT, sizeof(packet));
    CHECK(api.ac4_finish(reader, &b) == OOA_OK);
    guard(&b, END_FIELD(ooa_ac4_block, object_updates));
    CHECK(b.frames == 2048 && b.channels == 3 && b.pcm && b.object_update_count == 6 && b.object_updates);
    for (unsigned i = 0; i < b.object_update_count; ++i) {
        const ooa_ac4_object_update* u = &b.object_updates[i];
        CHECK(u->signal_index == i % 3 && u->sample_offset == (i < 3 ? 9u : 105u));
        CHECK(u->ramp_samples == (i < 3 ? 0u : 512u));
    }
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 84
_Static_assert(OOA_CAP_AC4_HFR == 52 && OOA_AC4_HFR == 32768u, "ABI 1.84 HFR identifiers");

static void high_rate_packets(ooa_ac4_config config, uint32_t minimum) {
    /* fixtures.ac4_hfr.fragment(frame(3, i, index=3, dialnorm=95+i,
       independent=i==0), 8, 2, 2*i). Each pair splits the OAMD data
       and the two-byte audio size across transmission frames. */
    static const uint8_t packets[] = {
        0xac, 0x40, 0x00, 0x13, 0x80, 0x06, 0x33, 0x12, 0x00, 0x00, 0x95, 0xa7,
        0x19, 0x80, 0x30, 0x02, 0x00, 0x40, 0x5f, 0x04, 0x00, 0xc8, 0x00,
        0xac, 0x40, 0x00, 0x27, 0x80, 0x16, 0x13, 0x12, 0x00, 0x00, 0x15, 0x27,
        0x09, 0x80, 0x00, 0x14, 0x03, 0xc0, 0x80, 0x20, 0x3e, 0x0c, 0x8e, 0xf8,
        0x32, 0x73, 0xe0, 0xc0, 0x18, 0x61, 0x4f, 0x58, 0x42, 0xeb, 0x80, 0x42,
        0xab, 0x60, 0x42, 0xcb, 0xa0, 0x00, 0x20,
        0xac, 0x40, 0x00, 0x13, 0x80, 0x26, 0x13, 0x12, 0x00, 0x00, 0x15, 0x27,
        0x09, 0x80, 0x30, 0x02, 0x00, 0x40, 0x60, 0x04, 0x00, 0xc8, 0x00,
        0xac, 0x40, 0x00, 0x20, 0x80, 0x36, 0x13, 0x12, 0x00, 0x00, 0x15, 0x27,
        0x09, 0x80, 0x00, 0x06, 0x03, 0xc0, 0x80, 0x33, 0x30, 0x18, 0x61, 0x4f,
        0x58, 0x42, 0xeb, 0x80, 0x42, 0xab, 0x60, 0x42, 0xcb, 0xa0, 0x00, 0x20
    };
    /* IMDCT and direct convolution at output samples 1600 and 3202,
       using ac4_objects_cli.SPECTRA[3] and ac4_rate_cli.filtered_at. */
    static const double last[][3] = {
        {-0.014431801628, -0.004104818521, -0.007041956346},
        {-0.015210730972, -0.004311202614, -0.007417155960}
    };
    ooa_ac4_reader* reader = create(config, OOA_OK);
    ooa_ac4_block b = {.struct_size = sizeof(b)};
    push(reader, packets, sizeof(packets), &b, OOA_UNSUPPORTED, 0);
    api.ac4_destroy(reader);

    config.required_flags |= OOA_AC4_HFR;
    reader = create(config, OOA_OK);
    memset(&b, 0xa5, sizeof(b));
    const uint32_t sizes[] = {23, 43, 23, 36};
    uint32_t offset = 0;
    for (unsigned i = 0; i < 4; ++i) {
        // A rejected continuation must preserve both the buffered slices
        // and any complete frame still in resampler lookahead.
        const uint32_t short_size = i ? minimum - 1 : END_FIELD(ooa_ac4_block, object_divergence);
        b.struct_size = short_size;
        push(reader, packets + offset, sizeof(packets) - offset, &b, OOA_ABI_MISMATCH, 0);
        guard(&b, short_size);
        b.struct_size = minimum;
        push(reader, packets + offset, sizeof(packets) - offset, &b, i == 3 ? OOA_OK : OOA_NEED_INPUT, sizes[i]);
        offset += sizes[i];
    }
    for (unsigned i = 0; i < 2; ++i) {
        if (i) {
            b.struct_size = minimum - 1;
            CHECK(api.ac4_finish(reader, &b) == OOA_ABI_MISMATCH);
            b.struct_size = minimum;
            CHECK(api.ac4_finish(reader, &b) == OOA_OK);
        }
        CHECK(b.written_size == minimum && b.rate_fraction == 2 && b.audio_frame_rate_index == 3);
#if OOA_ABI_MINOR >= 85
        if (config.required_flags & OOA_AC4_PRESENTATION_INDEX)
            CHECK(b.presentation_index == 0 && b.presentation_count == 1 && !b.presentation_id_present);
#endif
        CHECK(b.epoch == epoch && b.access_unit == 2 * i && b.sequence_counter == 2 * i && b.independent == !i);
        CHECK(b.frame_rate_index == 8 && b.lookahead_access_units == 3 && b.sample_rate == 48000);
        CHECK(b.source_byte_offset == 66 * i && b.source_bytes == (i ? 59u : 66u));
        CHECK(b.start_sample == 1601 * i && b.frames == 1601 + i && b.input_dialnorm_dbfs == -23.75 - i / 4.);
        CHECK(b.channel_mode == OOA_AC4_OBJECT_SIGNALS && b.channels == 3 && b.pcm);
        CHECK(b.object_update_count == 3 && b.object_updates);
        for (unsigned ch = 0; ch < b.channels; ++ch) {
            CHECK(fabs(b.pcm[(b.frames - 1) * b.channels + ch] - last[i][ch]) < 5e-8);
            CHECK(b.object_updates[ch].signal_index == ch && fabs(b.object_updates[ch].x - 7. * ch / 62) < 1e-12);
        }
    }
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);
}

static void high_rate(ooa_ac4_config config, unsigned asf) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_AC4_HFR};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    const uint32_t direct = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD;
    config.required_flags = direct | OOA_AC4_HFR;
    if (api.abi_minor < 84) {
        CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
        create(config, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == asf);
    query.required_flags = OOA_AC4_HFR;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
    if (!asf) {
        create(config, OOA_UNSUPPORTED);
        return;
    }
    config.required_flags = OOA_AC4_HFR;
    create(config, OOA_INVALID_ARGUMENT);
    config.required_flags = OOA_AC4_HFR | OOA_AC4_ASF_MULTICHANNEL;
    create(config, OOA_INVALID_ARGUMENT);

    config.required_flags = direct;
    high_rate_packets(config, END_FIELD(ooa_ac4_block, audio_frame_rate_index));
}
#endif

#if OOA_ABI_MINOR >= 86
static void switching(ooa_ac4_config base, const uint8_t* bytes, uint32_t size) {
    CHECK(api.written_size >= END_FIELD(ooa_api_v1, ac4_playback_select) && api.ac4_playback_select);
    base.required_flags = OOA_AC4_PRESENTATION_ID;
    base.presentation = 0;
    /* The two configs use different prefix lengths with the same extended stride. */
    struct Entry { ooa_ac4_config cfg; uint64_t future; } entries[] = {{base, 0}, {base, 0}};
    entries[0].cfg.struct_size = sizeof(struct Entry);
    ooa_array input = {entries, 2, sizeof(struct Entry)};
    ooa_ac4_playback* player = (ooa_ac4_playback*)(uintptr_t)1;
    CHECK(api.ac4_playback_create(input, &player) == OOA_INVALID_ARGUMENT && !player);
    entries[1].cfg.presentation = 7;
    entries[1].cfg.epoch++;
    CHECK(api.ac4_playback_create(input, &player) == OOA_INVALID_ARGUMENT && !player);
    entries[1].cfg.epoch--;
    entries[1].cfg.input_mode = OOA_ACCESS_UNIT;
    CHECK(api.ac4_playback_create(input, &player) == OOA_INVALID_ARGUMENT && !player);
    entries[1].cfg.input_mode = OOA_BYTE_STREAM;
    entries[1].cfg.struct_size--;
    CHECK(api.ac4_playback_create(input, &player) == OOA_ABI_MISMATCH && !player);
    entries[1].cfg.struct_size++;
    CHECK(api.ac4_playback_create(input, &player) == OOA_OK && player);

    uint32_t used = 99;
    ooa_ac4_interval interval = {.struct_size = END_FIELD(ooa_ac4_interval, blocks) - 1};
    CHECK(api.ac4_playback_push(player, bytes, size, &used, &interval) == OOA_ABI_MISMATCH && !used);
    CHECK(api.ac4_playback_finish(player, &interval) == OOA_ABI_MISMATCH);
    interval.struct_size++;
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(api.ac4_playback_push(player, bytes, 1, &used, &interval) == OOA_NEED_INPUT && used == 1);
        CHECK(api.ac4_playback_push(player, bytes + 1, size - 1, &used, &interval) == OOA_OK && used == size - 1);
        CHECK(interval.written_size == interval.struct_size && interval.blocks.count == 2);
        CHECK(interval.selected_id == (i ? 7u : 0u) && interval.frames == 2048 &&
              !interval.start_sample && interval.sample_rate == 44100);
        CHECK(api.ac4_playback_select(player, 5) == OOA_NOT_FOUND);
        CHECK(api.ac4_playback_select(player, 7) == OOA_OK);
        const ooa_ac4_block* a = interval.blocks.data;
        const ooa_ac4_block* b = (const ooa_ac4_block*)((const uint8_t*)a + interval.blocks.stride);
        CHECK(a->epoch == epoch + i && b->epoch == a->epoch && a->frames == b->frames);
        CHECK(a->presentation_id == 0 && b->presentation_id == 7 && a->pcm != b->pcm);
        CHECK(fabs(a->pcm[2047] - 0.093990475926) < 2e-8 && b->pcm[2047] == -a->pcm[2047]);
        CHECK(api.ac4_playback_finish(player, &interval) == OOA_END);
        CHECK(api.ac4_playback_select(player, 0) == OOA_INVALID_STATE);
        if (!i) CHECK(api.ac4_playback_reset(player, epoch + 1) == OOA_OK);
    }
    api.ac4_playback_destroy(player);
}
#endif

#if OOA_ABI_MINOR >= 85
_Static_assert(OOA_CAP_AC4_PRESENTATION == 53 && OOA_AC4_PRESENTATION_INDEX == 65536u &&
               OOA_AC4_PRESENTATION_ID == 131072u, "ABI 1.85 presentation identifiers");

static void presentations(ooa_ac4_config config, unsigned asf) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_AC4_PRESENTATION};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    if (api.abi_minor < 85) {
        CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
    } else {
        CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == asf);
    }
    const uint32_t selectors[] = {OOA_AC4_PRESENTATION_INDEX, OOA_AC4_PRESENTATION_ID};
    for (unsigned i = 0; i < 2; ++i) {
        query.required_flags = config.required_flags = selectors[i];
        CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
        if (!asf || api.abi_minor < 85) {
            create(config, OOA_UNSUPPORTED);
        } else {
            config.struct_size = END_FIELD(ooa_ac4_config, presentation) - 1;
            create(config, OOA_ABI_MISMATCH);
        }
    }
    if (!asf || api.abi_minor < 85) return;
    config.struct_size = END_FIELD(ooa_ac4_config, presentation);
    config.required_flags = OOA_AC4_PRESENTATION_INDEX | OOA_AC4_PRESENTATION_ID;
    create(config, OOA_INVALID_ARGUMENT);

    /* fixtures.ac4_presentations.channels(17). X[85] = +256 for ID 0
       and -256 for ID 7. Both substreams use the same 44.1 kHz clock. */
    static const uint8_t pair[] = {
        0xac, 0x40, 0x00, 0x24, 0x01, 0x13, 0x68, 0x42, 0x00, 0x01, 0x08, 0x4e,
        0x00, 0x05, 0x20, 0x16, 0x02, 0xc0, 0x00, 0x0c, 0x28, 0x83, 0xc4, 0x0e,
        0xc2, 0x00, 0xb8, 0x01, 0x00, 0x00, 0x0c, 0x28, 0x83, 0xc4, 0x09, 0xc2,
        0x00, 0xc0, 0x01, 0x00
    };
#if OOA_ABI_MINOR >= 86
    if (api.abi_minor >= 86) switching(config, pair, sizeof(pair));
#endif
    const uint32_t minimum = END_FIELD(ooa_ac4_block, presentation_id_present);
    ooa_ac4_block b;
    for (unsigned i = 0; i < 2; ++i) {
        config.required_flags = selectors[i];
        for (unsigned index = 0; index < 2; ++index) {
            const unsigned id = index ? 7u : 0u;
            config.presentation = selectors[i] == OOA_AC4_PRESENTATION_ID ? id : index;
            ooa_ac4_reader* reader = create(config, OOA_OK);
            memset(&b, 0xa5, sizeof(b));
            b.struct_size = minimum - 1;
            push(reader, pair, sizeof(pair), &b, OOA_ABI_MISMATCH, 0);
            guard(&b, minimum - 1);
            b.struct_size = minimum;
            push(reader, pair, sizeof(pair), &b, OOA_OK, sizeof(pair));
            CHECK(b.written_size == minimum && b.epoch == epoch && b.source_bytes == sizeof(pair));
            CHECK(b.presentation_index == index && b.presentation_count == 2);
            CHECK(b.presentation_id_present == 1 && b.presentation_id == id);
            CHECK(b.sample_rate == 44100 && b.frames == 2048 && b.channels == 1 && b.pcm);
            CHECK(b.input_dialnorm_dbfs == (index ? -24 : -23));
            CHECK(fabs(b.pcm[2047] - (index ? -0.093990475926 : 0.093990475926)) < 2e-8);
            api.ac4_destroy(reader);
        }
        config.presentation = 2; /* The TOC has indices 0/1 and IDs 0/7. */
        ooa_ac4_reader* missing = create(config, OOA_OK);
        push(missing, pair, sizeof(pair), &b, OOA_UNSUPPORTED, 0);
        api.ac4_destroy(missing);
    }

    /* ABI 1.84 config and partial output prefixes retain whole fields only. */
    config.required_flags = 0;
    config.struct_size = END_FIELD(ooa_ac4_config, epoch);
    ooa_ac4_reader* reader = create(config, OOA_OK);
    push(reader, pair, sizeof(pair), &b, OOA_UNSUPPORTED, 0);
    for (uint32_t end = END_FIELD(ooa_ac4_block, audio_frame_rate_index); end < minimum; end += sizeof(uint32_t)) {
        CHECK(api.ac4_reset(reader, epoch) == OOA_OK);
        memset(&b, 0xa5, sizeof(b));
        b.struct_size = end + 1;
        push(reader, mono[0], sizeof(mono[0]), &b, OOA_OK, sizeof(mono[0]));
        CHECK(b.written_size == end && b.required_size >= minimum && ((const unsigned char*)&b)[end] == 0xa5);
        guard(&b, end + 1);
    }
    api.ac4_destroy(reader);

    config.struct_size = sizeof(config);
    config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD | OOA_AC4_PRESENTATION_INDEX;
    config.presentation = 0;
    high_rate_packets(config, minimum);
}
#endif

static void ajoc_modes(ooa_ac4_config config, unsigned enabled) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_AC4_AJOC_OBJECTS};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported <= enabled);
    const unsigned objects = info.supported;
#if OOA_ABI_MINOR >= 83
    ajoc_group_timing(config, objects);
#endif
#if OOA_ABI_MINOR >= 80
    zone_modes(config, enabled, objects);
#endif
#if OOA_ABI_MINOR >= 82
    divergence_modes(config, enabled);
#endif
#if OOA_ABI_MINOR >= 75
    direct_qmf(config, enabled, objects);
#endif
#if OOA_ABI_MINOR >= 68
    if (api.abi_minor >= 68) ajoc_rates(config, objects);
#endif
#if OOA_ABI_MINOR >= 72
    if (api.abi_minor >= 72)
        ajoc_adaptive(config, objects, OOA_CAP_AC4_AJOC_ADAPTIVE, OOA_AC4_AJOC_ADAPTIVE, OOA_AC4_AJOC_RATES);
#endif
#if OOA_ABI_MINOR >= 73
    if (api.abi_minor >= 73)
        ajoc_adaptive(config, objects, OOA_CAP_AC4_AJOC_ADAPTIVE_CORE, OOA_AC4_AJOC_ADAPTIVE_CORE,
                      OOA_AC4_AJOC_QIN_ORDER);
#endif
    query.feature = OOA_CAP_AC4_AJOC_WET;
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == objects);
    query.required_flags = OOA_AC4_AJOC_OBJECTS;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
    if (enabled) {
        config.required_flags = OOA_AC4_AJOC_CORE;
        ajoc_prefix(config);
    }
    config.required_flags = OOA_AC4_AJOC_OBJECTS;
    if (objects) ajoc_prefix(config);
    else create(config, OOA_UNSUPPORTED);
    config.required_flags = OOA_AC4_AJOC_WET;
    if (objects) {
        ajoc_prefix(config);
        wet_lfe(config);
    } else create(config, OOA_UNSUPPORTED);
    const uint32_t ajoc[] = {OOA_AC4_AJOC_CORE, OOA_AC4_AJOC_OBJECTS, OOA_AC4_AJOC_WET};
    const uint32_t other[] = {OOA_AC4_ASF_MULTICHANNEL, OOA_AC4_ASF_SEVEN_CHANNELS,
                              OOA_AC4_DIRECT_OBJECTS, OOA_AC4_BIND_OAMD};
    for (unsigned i = 0; i < sizeof(ajoc) / sizeof(*ajoc); ++i) {
        for (unsigned j = 0; j < i; ++j) {
            config.required_flags = ajoc[i] | ajoc[j];
            create(config, OOA_INVALID_ARGUMENT);
        }
        for (unsigned j = 0; j < sizeof(other) / sizeof(*other); ++j) {
            config.required_flags = ajoc[i] | other[j];
            create(config, OOA_INVALID_ARGUMENT);
        }
    }
}

#if OOA_ABI_MINOR >= 79
static void refined_position(ooa_ac4_config config, unsigned enabled) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_OAMD_PRECISION};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    if (api.abi_minor < 79) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    q.required_flags = OOA_AC4_BIND_OAMD;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!enabled) return;

    /* tests/ac4_precision.py: the standard point (10,14,6) has signed
       refinements (+2,-1,+1) in fifths of its horizontal/vertical grids. */
    static const uint8_t frame[] = {
        0xac, 0x40, 0x00, 0x22, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x56, 0x8c, 0x66,
        0x00, 0xc0, 0x48, 0x09, 0x64, 0x04, 0x00, 0xce, 0x72, 0x02, 0x94, 0x75, 0xb8,
        0xbd, 0x80, 0x00, 0x00, 0x0a, 0x21, 0x08, 0x5d, 0x70, 0x00, 0x00, 0x20
    };
    config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD;
    ooa_ac4_reader* reader = create(config, OOA_OK);
    ooa_ac4_block b = {.struct_size = END_FIELD(ooa_ac4_block, object_updates)};
    push(reader, frame, sizeof(frame), &b, OOA_OK, sizeof(frame));
    CHECK(b.frames == 2048 && b.channels == 1 && b.object_update_count == 1 && b.object_updates);
    const ooa_ac4_object_update* u = b.object_updates;
    CHECK(u->signal_index == 0 && u->sample_offset == 7 && u->ramp_samples == 512);
    CHECK(fabs(u->x - 52./310) < 1e-14 && fabs(u->y - 69./310) < 1e-14 && fabs(u->z - 31./75) < 1e-14);
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 88
static void grouped_channels(ooa_ac4_config config, unsigned enabled) {
    /* fixtures.ac4_grouped_channels.frame(1). M/S inversion gives
       X[1] = 8 in both channels, X[2] = -4 and +4 respectively. */
    static const uint8_t frame[] = {
        0xac, 0x40, 0x00, 0x1a, 0x80, 0x07, 0x73, 0x00, 0x00, 0x02,
        0x5c, 0x54, 0x00, 0xc0, 0x60, 0x60, 0x04, 0x00, 0x00, 0x10,
        0x30, 0x61, 0x03, 0x9c, 0x02, 0x05, 0x36, 0x00, 0x00, 0x20
    };
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_GROUPED_CHANNELS};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    config.required_flags = OOA_AC4_GROUPED_CHANNELS;
    if (api.abi_minor < 88) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(config, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    if (!enabled) {
        create(config, OOA_UNSUPPORTED);
        return;
    }
    ooa_ac4_reader* reader = create(config, OOA_OK);
    ooa_ac4_block b = {.struct_size = through_pcm - 1};
    push(reader, frame, sizeof(frame), &b, OOA_ABI_MISMATCH, 0);
    b.struct_size = sizeof(b);
    push(reader, frame, 3, &b, OOA_NEED_INPUT, 3);
    push(reader, frame + 3, sizeof(frame) - 3, &b, OOA_OK, sizeof(frame) - 3);
    CHECK(b.frames == 2048 && b.channels == 2 && b.pcm && b.start_sample == 0);
    CHECK(b.input_dialnorm_dbfs == -24 && b.source_bytes == sizeof(frame));
    /* Direct windowed cosine sums for the two coefficients. */
    CHECK(fabs(b.pcm[2000] + .00026567252747) < 2e-9 && fabs(b.pcm[2001] + .00002426621471) < 2e-9);
    CHECK(fabs(b.pcm[4094] - .00138689408762) < 2e-9 && fabs(b.pcm[4095] - .00414372752408) < 2e-9);
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);
    config.required_flags = OOA_AC4_GROUPED_CHANNELS | OOA_AC4_DIRECT_OBJECTS;
    create(config, OOA_INVALID_ARGUMENT);
    config.required_flags = OOA_AC4_GROUPED_CHANNELS | OOA_AC4_AJOC_CORE;
    create(config, OOA_INVALID_ARGUMENT);
}
#endif

#if OOA_ABI_MINOR >= 89
static void embedded_presentations(ooa_ac4_config config, unsigned enabled) {
    /* fixtures.ac4_embedded.shared(0, sus_ver=0, legacy=True). One mono
       spectrum is signalled by a legacy and a version-1 presentation. */
    static const uint8_t packet[] = {
        0xac, 0x40, 0x00, 0x1f, 0x40, 0x07, 0x68, 0x38, 0x86, 0x00, 0x02, 0xb3,
        0xd0, 0x00, 0xb0, 0xa1, 0x08, 0x50, 0x00, 0x14, 0x80, 0x18, 0x09, 0x58,
        0x04, 0x00, 0x00, 0x08, 0x20, 0x88, 0x1c, 0xe0, 0xb8, 0x01, 0x00
    };
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_EMBEDDED};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    if (api.abi_minor < 89) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    if (!enabled) return;
    float reference[2048];
    for (unsigned grouped = 0; grouped < 2; ++grouped) {
        config.required_flags = OOA_AC4_PRESENTATION_ID | (grouped ? OOA_AC4_GROUPED_CHANNELS : 0);
        config.presentation = grouped ? 33 : 1;
        ooa_ac4_reader* reader = create(config, OOA_OK);
        ooa_ac4_block b = {.struct_size = sizeof(b)};
        push(reader, packet, sizeof(packet), &b, OOA_OK, sizeof(packet));
        CHECK(b.presentation_id_present && b.presentation_id == config.presentation);
        CHECK(b.presentation_count == 2 && b.presentation_index == 1 - grouped);
        CHECK(b.input_dialnorm_dbfs == (grouped ? -22 : -23));
        CHECK(b.pcm && b.channels == 1 && b.frames == 2048 && fabs(b.pcm[1000]) > 1e-4);
        if (grouped) CHECK(memcmp(reference, b.pcm, sizeof(reference)) == 0);
        else memcpy(reference, b.pcm, sizeof(reference));
        CHECK(api.ac4_finish(reader, &b) == OOA_END);
        api.ac4_destroy(reader);
    }
}
#endif

#if OOA_ABI_MINOR >= 90
static void object_widths(ooa_ac4_config config, unsigned enabled) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_OAMD_WIDTH};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    const uint32_t direct = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD | OOA_AC4_BIND_ZONES;
    config.required_flags = direct | OOA_AC4_BIND_DIVERGENCE | OOA_AC4_BIND_WIDTH;
    if (api.abi_minor < 90) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(config, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.written_size >= END_FIELD(ooa_api_v1, ac4_width_gains) && api.ac4_width_gains);
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    q.required_flags = OOA_AC4_BIND_WIDTH;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    ooa_ac4_object_update point = {.active = 1, .gain = 1, .x = .5};
    ooa_ac4_zone zone = {.elevation = 1, .snap = 1};
    const ooa_ac4_width full = {1, 1, 1};
    double gains[10];
    CHECK(api.ac4_width_gains(OOA_5_1_4, &point, &zone, 1, &full, gains, 10) ==
          (enabled ? OOA_OK : OOA_UNSUPPORTED));
    if (!enabled) {
        create(config, OOA_UNSUPPORTED);
        return;
    }
    /* Snap on the centre speaker wins over both spatial controls. */
    for (unsigned ch = 0; ch < 10; ++ch) CHECK(gains[ch] == (ch == 2));
    const ooa_ac4_width invalid[] = {{-.01, 0, 0}, {0, 1.01, 0}, {0, 0, NAN}};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i)
        CHECK(api.ac4_width_gains(OOA_5_1_4, &point, &zone, 0, &invalid[i], gains, 10) == OOA_INVALID_ARGUMENT);
    CHECK(api.ac4_width_gains(OOA_5_1_4, &point, &zone, 0, NULL, gains, 10) == OOA_INVALID_ARGUMENT);
    config.required_flags = direct | OOA_AC4_BIND_WIDTH;
    create(config, OOA_INVALID_ARGUMENT);

    /* ac4_objects_cli.frame(2, 0, index=3) with fixtures.ac4_width.
       At sample 32 the first point resets only its width and the second
       reuses both its radial width and its divergence. */
    static const uint8_t frame[] = {
        0xac, 0x40, 0x00, 0x2d, 0x80, 0x04, 0xf3, 0x10, 0x00, 0x01, 0x2b, 0x4a, 0x33,
        0x00, 0x60, 0x40, 0x06, 0x00, 0x60, 0x04, 0x00, 0xce, 0x04, 0x00, 0x08, 0xa6,
        0x65, 0xe1, 0x96, 0x3d, 0x2c, 0x97, 0xc0, 0x85, 0x26, 0x19, 0x80, 0x00, 0x10,
        0x30, 0x61, 0x03, 0x9c, 0x02, 0x05, 0x36, 0x00, 0x00, 0x20
    };
    config.required_flags = direct | OOA_AC4_BIND_DIVERGENCE;
    ooa_ac4_reader* reader = create(config, OOA_OK);
    ooa_ac4_block b = {.struct_size = sizeof(b)};
    push(reader, frame, sizeof(frame), &b, OOA_UNSUPPORTED, 0);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.ac4_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_OAMD);
    api.ac4_destroy(reader);

    /* The width array is required even with a selector and HFR enabled. */
    config.required_flags |= OOA_AC4_BIND_WIDTH | OOA_AC4_PRESENTATION_INDEX | OOA_AC4_HFR;
    reader = create(config, OOA_OK);
    const uint32_t minimum = END_FIELD(ooa_ac4_block, object_widths);
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_ac4_block, presentation_id_present);
    push(reader, frame, sizeof(frame), &b, OOA_ABI_MISMATCH, 0);
    guard(&b, END_FIELD(ooa_ac4_block, presentation_id_present));
    b.struct_size = minimum;
    push(reader, frame, 1, &b, OOA_NEED_INPUT, 1);
    b.struct_size = minimum - 1;
    push(reader, frame + 1, sizeof(frame) - 1, &b, OOA_ABI_MISMATCH, 0);
    guard(&b, minimum - 1);
    b.struct_size = minimum;
    push(reader, frame + 1, sizeof(frame) - 1, &b, OOA_NEED_INPUT, sizeof(frame) - 1);
    CHECK(api.ac4_reset(reader, epoch + 1) == OOA_OK);
    push(reader, frame, sizeof(frame), &b, OOA_NEED_INPUT, sizeof(frame));
    push(reader, no_updates, sizeof(no_updates), &b, OOA_OK, sizeof(no_updates));
    guard(&b, minimum);
    CHECK(b.written_size == minimum && b.epoch == epoch + 1 && !b.access_unit && b.source_bytes == sizeof(frame));
    direct_pair(&b);
    CHECK(b.object_updates && b.object_zones && b.object_divergence && b.object_widths);
    for (unsigned i = 0; i < 4; ++i) {
        const ooa_ac4_object_update* u = b.object_updates + i;
        const ooa_ac4_width* w = b.object_widths + i;
        CHECK(u->active && u->sample_offset == 32 * (i / 2) && u->signal_index == i % 2);
        CHECK(b.object_divergence[i] == i % 2);
        if (i % 2) CHECK(w->x == 12./31 && w->y == w->x && w->z == w->x);
        else if (!i) CHECK(w->x == 5./31 && w->y == 17./31 && w->z == 29./31);
        else CHECK(!w->x && !w->y && !w->z);
    }
    /* Direct sum over the 40 x 40 x 20 allocentric grid. At this
       position the front-right X integral falls below the 10^-6.5 floor. */
    const double expected[10] = {
        .473844717304, .000000223078, .647175491225, 0, .416141845949, .223975127009,
        .307285793812, .165386815498, .094506816198, .050865291168
    };
    CHECK(api.ac4_width_gains(OOA_5_1_4, b.object_updates, b.object_zones, 0, b.object_widths, gains, 10) == OOA_OK);
    for (unsigned ch = 0; ch < 10; ++ch) CHECK(fabs(gains[ch] - expected[ch]) < 1e-11);
    double original[10];
    CHECK(api.ac4_point_gains(OOA_5_1_4, b.object_updates, b.object_zones, original, 10) == OOA_OK);
    CHECK(api.ac4_width_gains(OOA_5_1_4, b.object_updates + 2, b.object_zones + 2,
                              0, b.object_widths + 2, gains, 10) == OOA_OK);
    CHECK(memcmp(gains, original, sizeof(gains)) == 0);
    b.struct_size = minimum - 1;
    CHECK(api.ac4_finish(reader, &b) == OOA_ABI_MISMATCH);
    b.struct_size = minimum;
    CHECK(api.ac4_finish(reader, &b) == OOA_OK && b.access_unit == 1 && b.start_sample == 1601);
    CHECK(!b.object_update_count && !b.object_widths);
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 91
_Static_assert(OOA_CAP_AC4_OAMD_ANCHORS == 62 && OOA_AC4_BIND_ANCHORS == 1048576u,
               "ABI 1.91 OAMD anchor identifiers");

static void anchor_targets(const ooa_ac4_block* b) {
    const ooa_ac4_screen screen = {.75, .5, .5, .5};
    /* TS 103 448 pseudocode 1 on signal 1. The screen maps (0,1/3)
       to (1/2,2/3). Weight (1 - (1/2)^2)/2 gives (3/16,11/24).
       Excluding the back leaves L/C and Tfl/Tfr as the two pairs. */
    const double pi = acos(-1.), height = 11 * pi / 48, x = 3 * pi / 16;
    const double shifted[8] = {
        cos(height) * cos(x), 0, cos(height) * sin(x), 0, 0, 0,
        sin(height) * cos(x / 2), sin(height) * sin(x / 2)
    };
    /* Signal 0, full screen. Normalized sum of the two EAR extent
       vectors at -12/31 +/- .608529, as in ac4_width.py. */
    const double spread[8] = {.647769434076, .276528504401, .709877980029};
    const double snapped[8] = {0, 0, 1};
    const double* expected[] = {spread, shifted, snapped, shifted};
    CHECK(b->object_updates && b->object_zones && b->object_divergence && b->object_widths && b->object_anchors);
    for (unsigned i = 0; i < 4; ++i) {
        const ooa_ac4_object_update* u = b->object_updates + i;
        const ooa_ac4_zone* z = b->object_zones + i;
        const ooa_ac4_width* w = b->object_widths + i;
        const ooa_ac4_anchor* a = b->object_anchors + i;
        CHECK(u->signal_index == i % 2 && u->active && u->sample_offset == 32 * (i / 2) && !u->ramp_samples);
        CHECK(z->snap && z->elevation && z->zone_mask == (i % 2 ? OOA_ZONE_EXCLUDE_BACK : OOA_ZONE_SCREEN_ONLY));
        if (i % 2) {
            CHECK(u->x == 0 && u->y == .5 && u->z == 1. / 3);
            CHECK(a->screen_factor == .5 && a->depth_exponent == 2 && a->distance_factor == INFINITY);
        } else if (!i) {
            CHECK(a->screen_factor == .625 && a->depth_exponent == .5 && a->distance_factor == 10);
        } else {
            CHECK(!a->screen_factor && !a->depth_exponent && !a->distance_factor);
        }
        double gains[8];
        CHECK(api.ac4_anchor_gains(OOA_5_1_2_TOP_FRONT, u, z, b->object_divergence[i], w, a,
                                   i ? &screen : NULL, gains, 8) == OOA_OK);
        for (unsigned ch = 0; ch < 8; ++ch) CHECK(fabs(gains[ch] - expected[i][ch]) < 1e-11);
    }
}

static void object_anchors(ooa_ac4_config config, unsigned enabled) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_OAMD_ANCHORS};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    const uint32_t width = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD | OOA_AC4_BIND_ZONES |
                           OOA_AC4_BIND_DIVERGENCE | OOA_AC4_BIND_WIDTH;
    config.required_flags = width | OOA_AC4_BIND_ANCHORS;
    if (api.abi_minor < 91) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(config, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.written_size >= END_FIELD(ooa_api_v1, ac4_anchor_gains) && api.ac4_anchor_gains);
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    q.required_flags = OOA_AC4_BIND_ANCHORS;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    const ooa_ac4_object_update point = {.active = 1, .gain = .25, .x = .375};
    const ooa_ac4_zone zone = {.elevation = 1, .snap = 1};
    const ooa_ac4_width zero = {0};
    const ooa_ac4_anchor distance_only = {0, 0, INFINITY};
    double gains[6];
    CHECK(api.ac4_anchor_gains(OOA_5_1, &point, &zone, 0, &zero, &distance_only, NULL, gains, 6) ==
          (enabled ? OOA_OK : OOA_UNSUPPORTED));
    if (!enabled) {
        create(config, OOA_UNSUPPORTED);
        return;
    }
    /* Distance alone preserves both snap and level. */
    for (unsigned ch = 0; ch < 6; ++ch) CHECK(gains[ch] == (ch == 2 ? .25 : 0));
    const ooa_ac4_anchor invalid[] = {
        {1.1, 1, 0}, {0, 1, 0}, {.5, 0, 0}, {.5, 2.1, 0}, {.5, NAN, 0}, {0, 0, 1}, {0, 0, -INFINITY}
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i)
        CHECK(api.ac4_anchor_gains(OOA_5_1, &point, &zone, 0, &zero, &invalid[i], NULL,
                                   gains, 6) == OOA_INVALID_ARGUMENT);
    CHECK(api.ac4_anchor_gains(OOA_5_1, &point, &zone, 0, &zero, NULL, NULL, gains, 6) == OOA_INVALID_ARGUMENT);
    const ooa_ac4_anchor linked = {1, 1, 0};
    const ooa_ac4_screen outside[] = {
        {.5, 0, 0, 1}, {.5, 0, 1, 0}, {.24, 0, .5, 1}, {.5, -.51, 1, .5}, {NAN, 0, 1, 1}
    };
    for (unsigned i = 0; i < sizeof(outside) / sizeof(*outside); ++i)
        CHECK(api.ac4_anchor_gains(OOA_5_1, &point, &zone, 0, &zero, &linked, &outside[i],
                                   gains, 6) == OOA_INVALID_ARGUMENT);
    config.required_flags &= ~OOA_AC4_BIND_WIDTH;
    create(config, OOA_INVALID_ARGUMENT);

    /* fixtures.ac4_anchors.anchor_frame(). At sample 32 signal 0 resets
       its other properties and signal 1 reuses all rendering data. */
    static const uint8_t frame[] = {
        0xac, 0x40, 0x00, 0x2f, 0x80, 0x04, 0xf3, 0x10, 0x00, 0x01, 0x2b, 0x4a, 0x33,
        0x00, 0x60, 0x48, 0x06, 0x00, 0x60, 0x04, 0x00, 0xce, 0x04, 0x00, 0x08, 0xa6,
        0x65, 0xd6, 0x3e, 0x58, 0xf6, 0x2a, 0x12, 0xc9, 0x01, 0xfa, 0xa9, 0x33, 0xe6,
        0x00, 0x10, 0x30, 0x61, 0x03, 0x9c, 0x02, 0x05, 0x36, 0x00, 0x00, 0x20
    };
    config.required_flags = width;
    ooa_ac4_reader* reader = create(config, OOA_OK);
    ooa_ac4_block b = {.struct_size = sizeof(b)};
    push(reader, frame, sizeof(frame), &b, OOA_UNSUPPORTED, 0);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.ac4_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_OAMD);
    api.ac4_destroy(reader);

    /* Decode the same two AUs without binding to check the complete
       object signals across the update and the resampler drain. */
    config.required_flags = OOA_AC4_DIRECT_OBJECTS;
    ooa_ac4_reader* plain = create(config, OOA_OK);
    ooa_ac4_block ref = {.struct_size = sizeof(ref)};
    push(plain, frame, sizeof(frame), &ref, OOA_NEED_INPUT, sizeof(frame));
    push(plain, no_updates, sizeof(no_updates), &ref, OOA_OK, sizeof(no_updates));
    CHECK(ref.pcm && ref.channels == 2 && ref.frames == 1601 && !ref.object_anchors);

    config.required_flags = width | OOA_AC4_BIND_ANCHORS | OOA_AC4_PRESENTATION_INDEX | OOA_AC4_HFR;
    reader = create(config, OOA_OK);
    const uint32_t old = END_FIELD(ooa_ac4_block, object_widths);
    const uint32_t minimum = END_FIELD(ooa_ac4_block, object_anchors);
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = old;
    push(reader, frame, sizeof(frame), &b, OOA_ABI_MISMATCH, 0);
    guard(&b, old);
    b.struct_size = minimum;
    push(reader, frame, sizeof(frame), &b, OOA_NEED_INPUT, sizeof(frame));
    b.struct_size = minimum - 1;
    push(reader, no_updates, sizeof(no_updates), &b, OOA_ABI_MISMATCH, 0);
    guard(&b, minimum - 1);
    b.struct_size = minimum;
    push(reader, no_updates, sizeof(no_updates), &b, OOA_OK, sizeof(no_updates));
    CHECK(b.written_size == minimum && b.epoch == epoch && !b.access_unit && b.source_bytes == sizeof(frame));
    direct_pair(&b);
    CHECK(memcmp(b.pcm, ref.pcm, 2 * b.frames * sizeof(float)) == 0);
    anchor_targets(&b);
    b.struct_size = minimum - 1;
    CHECK(api.ac4_finish(reader, &b) == OOA_ABI_MISMATCH);
    b.struct_size = minimum;
    CHECK(api.ac4_finish(reader, &b) == OOA_OK && b.access_unit == 1 && b.start_sample == 1601);
    CHECK(!b.object_update_count && !b.object_anchors);
    CHECK(api.ac4_finish(plain, &ref) == OOA_OK && ref.pcm && ref.channels == 2 && ref.frames == 1602);
    CHECK(b.pcm && b.channels == 2 && b.frames == ref.frames);
    CHECK(memcmp(b.pcm, ref.pcm, 2 * b.frames * sizeof(float)) == 0);
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(plain);
    api.ac4_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 102
_Static_assert(OOA_CAP_AC4_DIRECT_LFE == 65 && OOA_AC4_DIRECT_LFE == 2097152u,
               "ABI 1.102 direct object LFE identifiers");

/* ac4_direct_lfe.frame(0, 1, lfe='z', word='a') and the dependent
   frame(1, 1, lfe=None, word='b'): X_LFE[0]=32, then X[1]=8, X[2]=-4.
   The p frames code the same objects without the LFE. */
static const uint8_t lfe_frames[2][39] = {
    {0xac, 0x40, 0x00, 0x23, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x56, 0x8e,
     0x66, 0x00, 0xc0, 0x38, 0x0c, 0x60, 0x04, 0x00, 0xc8, 0x80, 0x02, 0x84,
     0x07, 0xc1, 0x80, 0x00, 0x10, 0x22, 0x07, 0xbc, 0x08, 0x22, 0x07, 0x38,
     0x00, 0x00, 0x20},
    {0xac, 0x40, 0x00, 0x1d, 0x80, 0x17, 0x53, 0x10, 0x00, 0x00, 0x54, 0x8e,
     0x26, 0x00, 0xc0, 0x18, 0x0a, 0x60, 0x04, 0x00, 0xc8, 0x80, 0x26, 0x00,
     0x0c, 0x0c, 0x82, 0x08, 0x81, 0x4d, 0x80, 0x00, 0x20}
};
static const uint8_t plain_frames[2][33] = {
    {0xac, 0x40, 0x00, 0x1d, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x56, 0x8c,
     0x66, 0x00, 0xc0, 0x28, 0x08, 0x60, 0x04, 0x00, 0xc8, 0x80, 0x20, 0x3e,
     0x0c, 0x00, 0x08, 0x20, 0x88, 0x1c, 0xe0, 0x00, 0x20},
    {0xac, 0x40, 0x00, 0x1b, 0x80, 0x17, 0x53, 0x10, 0x00, 0x00, 0x54, 0x8c,
     0x26, 0x00, 0xc0, 0x18, 0x08, 0x60, 0x04, 0x00, 0xc8, 0x80, 0x30, 0x00,
     0x08, 0x20, 0x88, 0x14, 0xd8, 0x00, 0x20}
};

static uint32_t lfe_bytes(unsigned au) { return 4u + lfe_frames[au][3]; }

/* Decode both frames, collecting each interleaved block into pcm. */
static unsigned decode_pair(ooa_ac4_config config, const uint8_t (*frames)[39], const uint8_t (*plain)[33],
                            float* pcm, size_t capacity, ooa_ac4_block* blocks) {
    ooa_ac4_reader* reader = create(config, OOA_OK);
    unsigned count = 0;
    size_t used = 0;
    for (unsigned n = 0; n < 3; ++n) {
        ooa_ac4_block b = {.struct_size = sizeof(b)};
        ooa_status status;
        if (n < 2) {
            const uint8_t* data = frames ? frames[n] : plain[n];
            const uint32_t size = 4u + data[3];
            uint32_t used_bytes = 0;
            status = api.ac4_push(reader, data, size, &used_bytes, &b);
            CHECK(used_bytes == size && (status == OOA_OK || status == OOA_NEED_INPUT));
        } else {
            status = api.ac4_finish(reader, &b);
        }
        while (status == OOA_OK) {
            CHECK(used + (size_t)b.frames * b.channels <= capacity);
            memcpy(pcm + used, b.pcm, (size_t)b.frames * b.channels * sizeof(float));
            used += (size_t)b.frames * b.channels;
            blocks[count++] = b;
            if (n < 2) break;
            status = api.ac4_finish(reader, &b);
        }
        if (n == 2) CHECK(status == OOA_END);
    }
    api.ac4_destroy(reader);
    return count;
}

static void lfe_updates(const ooa_ac4_block* b) {
    /* Signal 0 is the non-dynamic LFE object at -6 dB; signal 1 the
       object at grid (0, 31), reused by the dependent frame. */
    CHECK(b->object_updates && b->object_update_count == 2);
    const ooa_ac4_object_update* u = b->object_updates;
    CHECK(u[0].signal_index == 0 && u[0].active && !u[0].sample_offset && u[0].priority == 1);
    CHECK(fabs(u[0].gain - pow(10, -6. / 20)) < 1e-12 && !u[0].x && !u[0].y && !u[0].z);
    CHECK(u[1].signal_index == 1 && u[1].active && !u[1].sample_offset && u[1].gain == 1);
    CHECK(u[1].x == 0 && u[1].y == .5 && u[1].z == 0);
}

static void direct_lfe(ooa_ac4_config config, unsigned asf) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_DIRECT_LFE};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_DIRECT_LFE;
    if (api.abi_minor < 102) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(config, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == asf);
    q.required_flags = OOA_AC4_DIRECT_LFE;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!asf) {
        create(config, OOA_UNSUPPORTED);
        return;
    }
    /* The flag only refines direct objects. */
    const uint32_t invalid[] = {
        0, OOA_AC4_BIND_OAMD, OOA_AC4_ASF_MULTICHANNEL, OOA_AC4_GROUPED_CHANNELS, OOA_AC4_AJOC_CORE,
        OOA_AC4_AJOC_ADAPTIVE_CORE, OOA_AC4_DIRECT_OBJECTS | OOA_AC4_ASF_MULTICHANNEL
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        config.required_flags = invalid[i] | OOA_AC4_DIRECT_LFE;
        create(config, OOA_INVALID_ARGUMENT);
    }

    /* Existing configurations keep refusing the LFE, also after reset. */
    for (unsigned bind = 0; bind <= 1; ++bind) {
        config.required_flags = OOA_AC4_DIRECT_OBJECTS | (bind ? OOA_AC4_BIND_OAMD : 0);
        ooa_ac4_reader* reader = create(config, OOA_OK);
        ooa_ac4_block b = {.struct_size = sizeof(b)};
        for (unsigned round = 0; round < 2; ++round) {
            push(reader, lfe_frames[0], lfe_bytes(0), &b, OOA_UNSUPPORTED, 0);
            ooa_diagnostic d = {.struct_size = sizeof(d)};
            CHECK(api.ac4_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED);
            CHECK(d.stage == OOA_STAGE_BASE && !d.access_unit && !d.source_byte_offset);
            CHECK(api.ac4_reset(reader, epoch + 1) == OOA_OK);
        }
        api.ac4_destroy(reader);
    }

    /* Plain direct objects without the LFE, for comparison. */
    enum { capacity = 2 * 2 * 2048 + 4096 };
    static float plain[capacity], lfe[capacity];
    ooa_ac4_block plain_blocks[4], lfe_blocks[4];
    config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD;
    const unsigned plain_count = decode_pair(config, NULL, plain_frames, plain, capacity, plain_blocks);
    CHECK(plain_count == 2 && plain_blocks[0].channel_mode == OOA_AC4_OBJECT_SIGNALS);
    CHECK(plain_blocks[0].channels == 1 && plain_blocks[1].channels == 1);

    /* A group without an LFE keeps OBJECT_SIGNALS under the new flag. */
    static float same[capacity];
    ooa_ac4_block same_blocks[4];
    config.required_flags |= OOA_AC4_DIRECT_LFE;
    CHECK(decode_pair(config, NULL, plain_frames, same, capacity, same_blocks) == 2);
    CHECK(same_blocks[0].channel_mode == OOA_AC4_OBJECT_SIGNALS && same_blocks[0].channels == 1);
    CHECK(memcmp(same, plain, 2 * 2048 * sizeof(float)) == 0);

    /* Raw signals, with an undersized output on push and retry. */
    for (unsigned bind = 0; bind <= 1; ++bind) {
        config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_DIRECT_LFE | (bind ? OOA_AC4_BIND_OAMD : 0);
        ooa_ac4_reader* reader = create(config, OOA_OK);
        const uint32_t minimum = bind ? END_FIELD(ooa_ac4_block, object_updates)
                                      : END_FIELD(ooa_ac4_block, channel_mode);
        for (unsigned round = 0; round < 2; ++round) {
            /* Round 1 restarts after reset in a new epoch. */
            if (round) CHECK(api.ac4_reset(reader, epoch + 7) == OOA_OK);
            for (unsigned au = 0; au < 2; ++au) {
                ooa_ac4_block b;
                memset(&b, 0xa5, sizeof(b));
                b.struct_size = minimum - 1;
                push(reader, lfe_frames[au], lfe_bytes(au), &b, OOA_ABI_MISMATCH, 0);
                guard(&b, minimum - 1);
                b.struct_size = minimum;
                push(reader, lfe_frames[au], lfe_bytes(au), &b, OOA_OK, lfe_bytes(au));
                guard(&b, minimum);
                CHECK(b.epoch == (round ? epoch + 7 : epoch) && b.access_unit == au);
                CHECK(b.source_byte_offset == (au ? lfe_bytes(0) : 0) && b.source_bytes == lfe_bytes(au));
                CHECK(b.channel_mode == OOA_AC4_OBJECT_SIGNALS_LFE_FIRST && b.channels == 2 && b.pcm);
                CHECK(b.frames == plain_blocks[au].frames && b.sample_rate == plain_blocks[au].sample_rate);
                CHECK(b.start_sample == plain_blocks[au].start_sample && b.independent == !au);
                const float* ref = plain + (size_t)plain_blocks[0].frames * au;
                for (uint32_t n = 0; n < b.frames; ++n) CHECK(b.pcm[2 * n + 1] == ref[n]);
                /* Direct IMDCT sums of X_LFE[0]=32 (ac4_direct_lfe.reference). */
                if (!au) {
                    CHECK(fabs(b.pcm[2 * 100] - 0.000200548189) < 5e-9);
                    CHECK(fabs(b.pcm[2 * 700] - 0.001531887673) < 5e-9);
                    CHECK(fabs(b.pcm[2 * 1500] + 0.005392347663) < 5e-9);
                } else {
                    CHECK(fabs(b.pcm[2 * 300] + 0.013224480545) < 5e-9);
                    CHECK(fabs(b.pcm[2 * 1500] + 0.003792343446) < 5e-9);
                }
                if (!round) memcpy(lfe + 2 * (size_t)plain_blocks[0].frames * au, b.pcm,
                                   2 * (size_t)b.frames * sizeof(float));
                else CHECK(memcmp(lfe + 2 * (size_t)plain_blocks[0].frames * au, b.pcm,
                                  2 * (size_t)b.frames * sizeof(float)) == 0);
                if (bind) lfe_updates(&b);
            }
            ooa_ac4_block b = {.struct_size = sizeof(b)};
            CHECK(api.ac4_finish(reader, &b) == OOA_END);
        }
        api.ac4_destroy(reader);
    }

#if OOA_ABI_MINOR >= 75
    /* QMF: each signal passes its own bank, so the object equals the
       stream without the LFE and the updates are unchanged. */
    ooa_capability_query qmf_query = {.struct_size = sizeof(qmf_query), .feature = OOA_CAP_AC4_DIRECT_QMF};
    CHECK(api.query_capability(&qmf_query, &info) == OOA_OK);
    if (!info.supported) return;
    config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD | OOA_AC4_DIRECT_QMF;
    const unsigned qmf_plain = decode_pair(config, NULL, plain_frames, plain, capacity, plain_blocks);
    config.required_flags |= OOA_AC4_DIRECT_LFE;
    const unsigned qmf_lfe = decode_pair(config, lfe_frames, NULL, lfe, capacity, lfe_blocks);
    CHECK(qmf_plain == 2 && qmf_lfe == 2);
    for (unsigned au = 0; au < 2; ++au) {
        const ooa_ac4_block* b = lfe_blocks + au;
        CHECK(b->channel_mode == OOA_AC4_OBJECT_SIGNALS_LFE_FIRST && b->channels == 2);
        CHECK(b->frames == plain_blocks[au].frames && b->start_sample == plain_blocks[au].start_sample);
        CHECK(b->lookahead_access_units == plain_blocks[au].lookahead_access_units);
    }
    const size_t frames = (size_t)plain_blocks[0].frames + plain_blocks[1].frames;
    double energy = 0;
    for (size_t n = 0; n < frames; ++n) {
        CHECK(lfe[2 * n + 1] == plain[n]);
        energy += (double)lfe[2 * n] * lfe[2 * n];
    }
    CHECK(energy > 1e-6);
#endif
}
#endif

#if OOA_ABI_MINOR >= 103
_Static_assert(OOA_CAP_AC4_DIRECT_SUBSTREAMS == 66, "ABI 1.103 direct object substream identifier");

/* What a host can rely on for one direct object group, from the
   capability queries alone. Libraries before ABI 1.103 report "single"
   even if they happen to decode several substreams. */
enum { SUBSTREAMS_UNAVAILABLE, SUBSTREAMS_SINGLE, SUBSTREAMS_MULTIPLE };
static int capability(uint32_t feature) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = feature};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    const ooa_status status = api.query_capability(&q, &info);
    CHECK(status == OOA_OK || status == OOA_UNSUPPORTED);
    return status == OOA_OK && info.supported;
}
static unsigned direct_substream_support(void) {
    if (!capability(OOA_CAP_AC4_DIRECT_OBJECTS)) return SUBSTREAMS_UNAVAILABLE;
    return api.abi_minor >= 103 && capability(OOA_CAP_AC4_DIRECT_SUBSTREAMS) ? SUBSTREAMS_MULTIPLE
                                                                               : SUBSTREAMS_SINGLE;
}
static int direct_lfe_support(void) { return api.abi_minor >= 102 && capability(OOA_CAP_AC4_DIRECT_LFE); }

/* ac4_direct_substreams.group_frame(0, ...) with mono('a') (X[1]=8) and
   mono('b') (X[2]=-4) as two substreams of one group, objects at grid
   (0, 31) and (31, 4); each lane alone with the same position; and
   ac4_direct_lfe.lane_frame(0, ...) with an LFE (X[0]=32, -6 dB) coded
   in the first or in the second substream, the full-band objects keeping
   their positions. */
static const uint8_t two_lanes[48] = {
    0xac, 0x40, 0x00, 0x2c, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x41, 0xa3, 0x18, 0x63, 0x80, 0x00,
    0x18, 0x08, 0x01, 0x00, 0x20, 0x60, 0x04, 0x00, 0xc8, 0x80, 0x20, 0x3e, 0x0c, 0xbe, 0x20, 0x30,
    0x00, 0x08, 0x20, 0x88, 0x1c, 0xe0, 0x00, 0x20, 0x00, 0x08, 0x20, 0x88, 0x14, 0xd8, 0x00, 0x20};
static const uint8_t lane_a[33] = {
    0xac, 0x40, 0x00, 0x1d, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x56, 0x8c, 0x66, 0x00, 0xc0, 0x28,
    0x08, 0x60, 0x04, 0x00, 0xc8, 0x80, 0x20, 0x3e, 0x0c, 0x00, 0x08, 0x20, 0x88, 0x1c, 0xe0, 0x00,
    0x20};
static const uint8_t lane_b[33] = {
    0xac, 0x40, 0x00, 0x1d, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x56, 0x8c, 0x66, 0x00, 0xc0, 0x28,
    0x08, 0x60, 0x04, 0x00, 0xc8, 0x80, 0x2f, 0x88, 0x0c, 0x00, 0x08, 0x20, 0x88, 0x14, 0xd8, 0x00,
    0x20};
static const uint8_t lfe_first_lane[53] = {
    0xac, 0x40, 0x00, 0x31, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x41, 0xa3, 0x98, 0x63, 0x80, 0x00,
    0x18, 0x09, 0x01, 0x80, 0x20, 0x60, 0x04, 0x00, 0xc8, 0x80, 0x02, 0x84, 0x07, 0xc1, 0x97, 0xc4,
    0x06, 0x00, 0x10, 0x22, 0x07, 0xbc, 0x08, 0x22, 0x07, 0x38, 0x00, 0x00, 0x20, 0x00, 0x08, 0x20,
    0x88, 0x14, 0xd8, 0x00, 0x20};
static const uint8_t lfe_second_lane[53] = {
    0xac, 0x40, 0x00, 0x31, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x41, 0xa3, 0x18, 0x73, 0x80, 0x00,
    0x18, 0x09, 0x01, 0x00, 0x30, 0x60, 0x04, 0x00, 0xc8, 0x80, 0x20, 0x3e, 0x0c, 0x0a, 0x17, 0xc4,
    0x06, 0x00, 0x08, 0x20, 0x88, 0x1c, 0xe0, 0x00, 0x20, 0x00, 0x10, 0x22, 0x07, 0xbc, 0x08, 0x22,
    0x05, 0x36, 0x00, 0x00, 0x20};

enum { lane_frames = 2048, lane_capacity = 3 * lane_frames };
typedef struct {
    ooa_status status;
    uint32_t channels, channel_mode, frames, update_count;
    float pcm[lane_capacity];
    ooa_ac4_object_update updates[4];
} lane_result;

/* One independent frame, then drain. A refusal must come from the push,
   at the base stage of AU 0, byte 0, with nothing consumed. */
static void decode_lanes(ooa_ac4_config config, const uint8_t* data, uint32_t size, lane_result* r) {
    memset(r, 0, sizeof(*r));
    ooa_ac4_reader* reader = create(config, OOA_OK);
    ooa_ac4_block b = {.struct_size = sizeof(b)};
    uint32_t used = UINT32_MAX;
    r->status = api.ac4_push(reader, data, size, &used, &b);
    if (r->status == OOA_UNSUPPORTED) {
        ooa_diagnostic d = {.struct_size = sizeof(d)};
        CHECK(!used && api.ac4_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED);
        CHECK(d.stage == OOA_STAGE_BASE && !d.access_unit && !d.source_byte_offset);
        /* The reader recovers at the next independent frame of a group it accepts. */
        CHECK(api.ac4_reset(reader, epoch + 1) == OOA_OK);
        push(reader, lane_a, sizeof(lane_a), &b, OOA_OK, sizeof(lane_a));
        CHECK(b.channels == 1 && b.channel_mode == OOA_AC4_OBJECT_SIGNALS && b.epoch == epoch + 1);
        CHECK(api.ac4_finish(reader, &b) == OOA_END);
        api.ac4_destroy(reader);
        return;
    }
    /* Index 13 needs no lookahead: the block arrives with its AU. */
    CHECK(r->status == OOA_OK && used == size);
    CHECK(b.frames == lane_frames && b.channels <= 3 && b.object_update_count <= 4);
    r->channels = b.channels;
    r->channel_mode = b.channel_mode;
    r->frames = b.frames;
    memcpy(r->pcm, b.pcm, (size_t)b.frames * b.channels * sizeof(float));
    r->update_count = (uint32_t)b.object_update_count;
    if (b.object_update_count) memcpy(r->updates, b.object_updates, b.object_update_count * sizeof(*b.object_updates));
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);
}

/* Signal k of a equals signal j of b, bit for bit. */
static int same_signal(const lane_result* a, uint32_t k, const lane_result* b, uint32_t j) {
    for (uint32_t t = 0; t < lane_frames; ++t)
        if (memcmp(&a->pcm[t * a->channels + k], &b->pcm[t * b->channels + j], sizeof(float))) return 0;
    return 1;
}

static void direct_substreams(ooa_ac4_config config, unsigned asf) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_DIRECT_SUBSTREAMS};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    const unsigned support = direct_substream_support();
    if (api.abi_minor < 103) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        CHECK(support == (asf ? SUBSTREAMS_SINGLE : SUBSTREAMS_UNAVAILABLE));
    } else {
        CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == asf);
        CHECK(support == (asf ? SUBSTREAMS_MULTIPLE : SUBSTREAMS_UNAVAILABLE));
        /* No option qualifies the answer: it describes OOA_AC4_DIRECT_OBJECTS itself. */
        const uint32_t flags[] = {OOA_AC4_DIRECT_OBJECTS, OOA_AC4_BIND_OAMD, OOA_AC4_DIRECT_LFE,
                                  OOA_AC4_DIRECT_QMF, OOA_AC4_HFR};
        for (unsigned i = 0; i < sizeof(flags) / sizeof(*flags); ++i) {
            q.required_flags = flags[i];
            CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        }
    }
    /* The substream answer and the LFE answer are independent. */
    const int lfe = direct_lfe_support();
    CHECK(lfe == (asf && api.abi_minor >= 102));
    if (!asf) return;

    static lane_result whole, first, second, other;
    for (unsigned bind = 0; bind <= 1; ++bind) {
        config.required_flags = OOA_AC4_DIRECT_OBJECTS | (bind ? OOA_AC4_BIND_OAMD : 0);
        /* Without OOA_AC4_DIRECT_LFE no library delivers an LFE, in
           either substream, whatever it reports for substreams. */
        decode_lanes(config, lfe_first_lane, sizeof(lfe_first_lane), &other);
        CHECK(other.status == OOA_UNSUPPORTED);
        decode_lanes(config, lfe_second_lane, sizeof(lfe_second_lane), &other);
        CHECK(other.status == OOA_UNSUPPORTED);

        decode_lanes(config, two_lanes, sizeof(two_lanes), &whole);
        if (support == SUBSTREAMS_SINGLE) {
            /* Libraries before 1.103 either decode the group or refuse it;
               neither result may contain an LFE. */
            CHECK(whole.status == OOA_UNSUPPORTED || whole.channel_mode == OOA_AC4_OBJECT_SIGNALS);
            if (!bind)
                fprintf(stderr, "ac4_host: ABI 1.%u library %s a two-substream direct object group\n",
                        api.abi_minor, whole.status == OOA_UNSUPPORTED ? "refuses" : "decodes");
            if (whole.status == OOA_UNSUPPORTED) continue;
        }
        CHECK(whole.status == OOA_OK && whole.channels == 2 && whole.channel_mode == OOA_AC4_OBJECT_SIGNALS);
        decode_lanes(config, lane_a, sizeof(lane_a), &first);
        decode_lanes(config, lane_b, sizeof(lane_b), &second);
        CHECK(first.channels == 1 && second.channels == 1);
        CHECK(same_signal(&whole, 0, &first, 0) && same_signal(&whole, 1, &second, 0));
        CHECK(whole.update_count == (bind ? 2u : 0u));
        if (bind) {
            /* Updates follow the declaration order of the substreams. */
            CHECK(first.update_count == 1 && second.update_count == 1);
            ooa_ac4_object_update u = second.updates[0];
            u.signal_index = 1;
            CHECK(!memcmp(&whole.updates[0], &first.updates[0], sizeof(u)) && !memcmp(&whole.updates[1], &u, sizeof(u)));
            CHECK(whole.updates[0].x == 0 && whole.updates[0].y == 31. / 62);
            CHECK(whole.updates[1].x == .5 && whole.updates[1].y == 4. / 62);
        }
    }
    if (!lfe) {
        /* A host that did not find the LFE capability must not set the flag;
           a library that lacks it refuses the flag at creation. */
        config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_DIRECT_LFE;
        create(config, OOA_UNSUPPORTED);
        return;
    }
    /* Only the two capabilities together promise an LFE in any lane. */
    if (support != SUBSTREAMS_MULTIPLE) return;
    for (unsigned bind = 0; bind <= 1; ++bind) {
        config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_DIRECT_LFE | (bind ? OOA_AC4_BIND_OAMD : 0);
        decode_lanes(config, lfe_second_lane, sizeof(lfe_second_lane), &second);
        CHECK(second.status == OOA_OK);
        /* With the opt-in, the first substream's LFE leads and the
           full-band objects keep their signals. */
        decode_lanes(config, lfe_first_lane, sizeof(lfe_first_lane), &other);
        CHECK(other.status == OOA_OK && other.channels == 3);
        CHECK(other.channel_mode == OOA_AC4_OBJECT_SIGNALS_LFE_FIRST);
        config.required_flags &= ~OOA_AC4_DIRECT_LFE;
        decode_lanes(config, two_lanes, sizeof(two_lanes), &whole);
        CHECK(same_signal(&other, 1, &whole, 0) && same_signal(&other, 2, &whole, 1));
        double energy = 0;
        for (uint32_t t = 0; t < lane_frames; ++t) energy += (double)other.pcm[3 * t] * other.pcm[3 * t];
        CHECK(energy > 1e-6);
        /* A group without an LFE is unchanged by the opt-in. */
        config.required_flags |= OOA_AC4_DIRECT_LFE;
        decode_lanes(config, two_lanes, sizeof(two_lanes), &first);
        CHECK(first.channel_mode == OOA_AC4_OBJECT_SIGNALS && first.channels == 2);
        CHECK(!memcmp(first.pcm, whole.pcm, 2 * lane_frames * sizeof(float)));
        CHECK(other.update_count == (bind ? 3u : 0u));
        if (bind) {
            CHECK(other.updates[0].signal_index == 0 && fabs(other.updates[0].gain - pow(10, -6. / 20)) < 1e-12);
            CHECK(!other.updates[0].x && !other.updates[0].y && !other.updates[0].z);
            for (unsigned k = 1; k < 3; ++k) {
                ooa_ac4_object_update u = whole.updates[k - 1];
                u.signal_index = k;
                CHECK(!memcmp(&other.updates[k], &u, sizeof(u)));
            }
        }
        /* Same signals and updates as the stream with the LFE first. */
        CHECK(second.channel_mode == OOA_AC4_OBJECT_SIGNALS_LFE_FIRST && second.channels == 3);
        CHECK(!memcmp(second.pcm, other.pcm, 3 * lane_frames * sizeof(float)));
        CHECK(second.update_count == other.update_count &&
              !memcmp(second.updates, other.updates, other.update_count * sizeof(*other.updates)));
    }
}
#endif

#if OOA_ABI_MINOR >= 109
/* fixtures.ac4_direct.shared_pair(). IDs 1 and 2 share audio slot 4.
   Their OAMD substreams stay separate as the TOC order reverses. */
static void shared_direct_pair(ooa_ac4_config config) {
    static const uint8_t packets[] = {
        0xac, 0x40, 0x00, 0x23, 0x80, 0x06, 0x28, 0x31, 0xa4, 0x00, 0x01, 0x31,
        0xc4, 0x00, 0x11, 0x6b, 0x89, 0xc1, 0xd2, 0xbc, 0x14, 0x74, 0x10, 0x03,
        0x00, 0x60, 0x04, 0x00, 0x80, 0x10, 0x60, 0x04, 0x00, 0x60, 0x04, 0x00,
        0xce, 0xce, 0x00, 0xac, 0x40, 0x00, 0x32, 0x80, 0x16, 0x08, 0x31, 0xa4,
        0x00, 0x00, 0x31, 0xc4, 0x00, 0x10, 0x6a, 0x89, 0xc0, 0xd2, 0xac, 0x14,
        0x34, 0x10, 0x00, 0x00, 0x00, 0x10, 0x04, 0x00, 0xc0, 0x52, 0x02, 0x0a,
        0x10, 0xd2, 0x02, 0xda, 0xfc, 0xf3, 0x63, 0xf3, 0xc0, 0x12, 0x08, 0x48,
        0x42, 0x17, 0x5c, 0x02, 0x15, 0x5b, 0x00, 0x00, 0x20, 0xac, 0x40, 0x00,
        0x23, 0x80, 0x26, 0x08, 0x31, 0xc4, 0x00, 0x10, 0x71, 0xa4, 0x00, 0x00,
        0x2a, 0x89, 0xc0, 0xd2, 0xac, 0x14, 0x34, 0x10, 0x03, 0x00, 0x60, 0x04,
        0x00, 0x80, 0x10, 0x60, 0x04, 0x00, 0x60, 0x04, 0x00, 0xce, 0xce, 0x00,
        0xac, 0x40, 0x00, 0x2c, 0x80, 0x36, 0x08, 0x31, 0xc4, 0x00, 0x10, 0x71,
        0xa4, 0x00, 0x00, 0x2a, 0x89, 0xc0, 0xd2, 0xac, 0x14, 0x34, 0x10, 0x00,
        0x00, 0x00, 0x0c, 0x01, 0x80, 0xc0, 0x62, 0x02, 0x90, 0xe2, 0x02, 0xcc,
        0x12, 0x08, 0x48, 0x42, 0x17, 0x5c, 0x02, 0x15, 0x5b, 0x00, 0x00, 0x20
    };
    /* Direct IMDCT with X[1]=8 and X[2]=-4, filtered at m*960/1001. */
    static const double sample[][2] = {{.004598745620, -.000743715485}, {.004668585952, -.000803654366}};
    config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD | OOA_AC4_DIRECT_BIND_SLOTS |
                            OOA_AC4_PRESENTATION_ID | OOA_AC4_HFR;
    ooa_ac4_config entries[] = {config, config};
    entries[0].presentation = 2;
    entries[1].presentation = 1;
    ooa_array configs = {entries, 2, sizeof(config)};
    ooa_ac4_playback* p;
    CHECK(api.ac4_playback_create(configs, &p) == OOA_OK);
    ooa_ac4_interval interval = {.struct_size = sizeof(interval)};
    uint32_t pos = 0;
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t used;
        CHECK(api.ac4_playback_push(p, packets + pos, sizeof(packets) - pos, &used, &interval) ==
              (i == 3 ? OOA_OK : OOA_NEED_INPUT));
        pos += used;
    }
    CHECK(pos == sizeof(packets));
    for (unsigned i = 0; i < 2; ++i) {
        if (i) CHECK(api.ac4_playback_finish(p, &interval) == OOA_OK);
        CHECK(interval.frames == 1601 + i && interval.start_sample == 1601*i);
        CHECK(interval.blocks.count == 2 && interval.blocks.stride >= END_FIELD(ooa_ac4_block, slots));
        const ooa_ac4_block* point = interval.blocks.data;
        const ooa_ac4_block* bed = (const ooa_ac4_block*)((const uint8_t*)point + interval.blocks.stride);
        CHECK(point->presentation_id == 2 && point->presentation_index == 1-i);
        CHECK(bed->presentation_id == 1 && bed->presentation_index == i);
        CHECK(point->access_unit == 2*i && bed->access_unit == 2*i);
        CHECK(point->rate_fraction == 2 && bed->rate_fraction == 2);
        CHECK(point->channels == 2 && bed->channels == 2);
        CHECK(point->frames == interval.frames && bed->frames == interval.frames);
        CHECK(point->object_update_count == 2 && bed->object_update_count == 2 && point->slots && bed->slots);
        CHECK(!memcmp(point->pcm, bed->pcm, 2 * interval.frames * sizeof(float)));
        for (unsigned j = 0; j < 2; ++j) {
            CHECK(fabs(point->pcm[3000+j] - sample[i][j]) < 4e-9);
            CHECK(point->slots[j].kind == OOA_OAMD_DYNAMIC && point->slots[j].dynamic_ordinal == j);
            CHECK(bed->slots[j].kind == OOA_OAMD_BED && bed->slots[j].bed_role == (j ? OOA_BED_RIGHT : OOA_BED_LEFT));
            const ooa_ac4_object_update* a = point->object_updates + j;
            const ooa_ac4_object_update* b = bed->object_updates + j;
            CHECK(a->sample_offset == 13+i && a->x == (45.-j)/62 && a->gain == 1);
            CHECK(b->sample_offset == 5+i && fabs(b->gain - (j ? 1. : pow(10., -6./20))) < 1e-14);
        }
    }
    CHECK(api.ac4_playback_finish(p, &interval) == OOA_END);
    api.ac4_playback_destroy(p);
}

static void direct_slots(ooa_ac4_config config, unsigned enabled) {
    const uint32_t base = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD;
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_DIRECT_SLOTS};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    config.required_flags = base | OOA_AC4_DIRECT_BIND_SLOTS;
    if (api.abi_minor < 109) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(config, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    if (!enabled) {
        create(config, OOA_UNSUPPORTED);
        return;
    }
    shared_direct_pair(config);
    config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_DIRECT_BIND_SLOTS;
    create(config, OOA_INVALID_ARGUMENT);
    config.required_flags = OOA_AC4_BIND_OAMD | OOA_AC4_DIRECT_BIND_SLOTS;
    create(config, OOA_INVALID_ARGUMENT);

    /* fixtures.ac4_direct.assigned(0, (2,2,1), ..., slots=(4,2,3)).
       Two stereo elements carry L/R/C/Ls (mask 0x17) or M1/M2/M3/U1.
       The final mono element carries an explicit LFE ahead of its point.
       All three arrays move coded signal 4 to the front. */
    static const uint8_t bed[] = {
        0xac, 0x40, 0x00, 0x4a, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x45, 0xa4,
        0xd0, 0x00, 0xb9, 0xd1, 0x23, 0x0e, 0x70, 0x10, 0x03, 0x01, 0x40, 0x34,
        0x06, 0x00, 0xd0, 0x60, 0x04, 0x00, 0xce, 0x72, 0x02, 0x0a, 0x12, 0x40,
        0xa1, 0xb5, 0xf9, 0xe0, 0x00, 0x12, 0x08, 0x48, 0x42, 0x16, 0x5d, 0x02,
        0x1a, 0x1a, 0x00, 0x00, 0x20, 0x00, 0x10, 0x22, 0x07, 0xbc, 0x08, 0x42,
        0x1b, 0x99, 0x00, 0x00, 0x20, 0x00, 0x12, 0x08, 0x48, 0x42, 0x17, 0x5c,
        0x02, 0x15, 0x5b, 0x00, 0x00, 0x20
    };
    static const uint8_t isf[] = {
        0xac, 0x40, 0x00, 0x48, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x45, 0xa4,
        0x60, 0xe8, 0x88, 0xc3, 0x9c, 0x04, 0x00, 0xc0, 0x50, 0x0d, 0x01, 0x80,
        0x34, 0x60, 0x04, 0x00, 0xce, 0x72, 0x02, 0x0a, 0x12, 0x40, 0xa1, 0xb5,
        0xf9, 0xe0, 0x00, 0x12, 0x08, 0x48, 0x42, 0x16, 0x5d, 0x02, 0x1a, 0x1a,
        0x00, 0x00, 0x20, 0x00, 0x10, 0x22, 0x07, 0xbc, 0x08, 0x42, 0x1b, 0x99,
        0x00, 0x00, 0x20, 0x00, 0x12, 0x08, 0x48, 0x42, 0x17, 0x5c, 0x02, 0x15,
        0x5b, 0x00, 0x00, 0x20
    };
    /* fixtures.ac4_direct.assigned(0, (5,), (bed_code(2),), bed_lfe_lane=0).
       Gains descend from -1 to -6 dB in Table 62 order. The fourth
       OAMD update (LFE) belongs to the first PCM signal. */
    static const uint8_t bed_51[] = {
        0xac, 0x40, 0x00, 0x39, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x56, 0xa3,
        0xa3, 0x30, 0x06, 0x03, 0x00, 0xe0, 0x60, 0x04, 0x00, 0xce, 0x72, 0x02,
        0x07, 0x81, 0x00, 0x22, 0x04, 0x80, 0x98, 0x14, 0x00, 0x00, 0x30, 0x22,
        0x07, 0xbc, 0x00, 0x42, 0x84, 0x21, 0x75, 0xc0, 0x21, 0x55, 0xb0, 0x85,
        0x08, 0x43, 0x43, 0x40, 0x43, 0x73, 0x21, 0x08, 0x42, 0xcb, 0xa0, 0x00,
        0x20
    };
    /* Sample 1500 from separate cosine sums, then Part 1 QMF
       analysis/synthesis. Spectrum bins 0..5 carry 32,8,-4,16,-2,1. */
    static const double sample[][6] = {
        {-0.005392347663, 0.003355512314, 0.001824289759, 0.004155116279, -0.000138726095, -0.000362982724},
        {-0.013973428868, -0.001170614967, -0.000964939652, 0.007493180223, -0.000768091122, 0.000044481909}
    };
    ooa_ac4_block b = {.struct_size = sizeof(b)};
#if OOA_ABI_MINOR >= 112
    /* The 1.109 prefix must still deliver the complete ordinary bed. */
    config.required_flags = base | OOA_AC4_DIRECT_BIND_SLOTS | OOA_AC4_DIRECT_LFE;
    ooa_ac4_reader* legacy = create(config, OOA_OK);
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_ac4_block, slots);
    push(legacy, bed, sizeof(bed), &b, OOA_OK, sizeof(bed));
    guard(&b, END_FIELD(ooa_ac4_block, slots));
    CHECK(b.slots && b.slots[3].bed_role == OOA_BED_CENTRE);
    api.ac4_destroy(legacy);

    config.required_flags |= OOA_AC4_ALLOW_DISTRIBUTED_BEDS;
    if (api.abi_minor < 112) {
        create(config, OOA_UNSUPPORTED);
    } else {
        uint8_t distributed[sizeof(bed)];
        memcpy(distributed, bed, sizeof(bed));
        distributed[30] |= 0x20; /* b_bed_object_chan_distribute in the group OAMD */
        ooa_ac4_reader* reader = create(config, OOA_OK);
        push(reader, distributed, sizeof(bed), &b, OOA_ABI_MISMATCH, 0);
        guard(&b, END_FIELD(ooa_ac4_block, slots));
        b.struct_size = END_FIELD(ooa_ac4_block, distribute_bed_channels);
        push(reader, distributed, sizeof(bed), &b, OOA_OK, sizeof(bed));
        CHECK(b.distribute_bed_channels == 1 && b.channels == 6 && b.slots);
        CHECK(b.slots[3].bed_role == OOA_BED_CENTRE && fabs(b.pcm[6*1500+3] - sample[0][3]) < 3e-9);
        CHECK(api.ac4_reset(reader, epoch+1) == OOA_OK);
        push(reader, bed, sizeof(bed), &b, OOA_OK, sizeof(bed));
        CHECK(!b.distribute_bed_channels && b.epoch == epoch+1);
        api.ac4_destroy(reader);
        config.required_flags = base | OOA_AC4_ALLOW_DISTRIBUTED_BEDS;
        create(config, OOA_INVALID_ARGUMENT);
    }
#endif
    const uint32_t required[] = {OOA_AC4_DIRECT_LFE, OOA_AC4_DIRECT_BIND_SLOTS};
    for (unsigned i = 0; i < 2; ++i) {
        config.required_flags = base | required[i];
        ooa_ac4_reader* r = create(config, OOA_OK);
        push(r, bed, sizeof(bed), &b, OOA_UNSUPPORTED, 0);
        api.ac4_destroy(r);
    }

    const unsigned qmf = capability(OOA_CAP_AC4_DIRECT_QMF);
    for (unsigned clock = 0; clock <= qmf; ++clock) {
        config.required_flags = base | OOA_AC4_DIRECT_LFE | OOA_AC4_DIRECT_BIND_SLOTS | OOA_AC4_BIND_ZONES;
        if (clock) config.required_flags |= OOA_AC4_DIRECT_QMF;
        ooa_ac4_reader* r = create(config, OOA_OK);
        for (unsigned format = 0; format < 2; ++format) {
            if (format) CHECK(api.ac4_reset(r, epoch + 1) == OOA_OK);
            const uint8_t* data = format ? isf : bed;
            const uint32_t bytes = format ? sizeof(isf) : sizeof(bed);
            memset(&b, 0xa5, sizeof(b));
            b.struct_size = END_FIELD(ooa_ac4_block, object_anchors);
            push(r, data, bytes, &b, OOA_ABI_MISMATCH, 0);
            guard(&b, END_FIELD(ooa_ac4_block, object_anchors));
            b.struct_size = sizeof(b);
            push(r, data, bytes, &b, clock ? OOA_NEED_INPUT : OOA_OK, bytes);
            if (clock) CHECK(api.ac4_finish(r, &b) == OOA_OK);
            CHECK(b.written_size >= END_FIELD(ooa_ac4_block, slots) && b.slots && b.pcm);
            CHECK(b.channels == 6 && b.channel_mode == OOA_AC4_OBJECT_SIGNALS_LFE_FIRST);
            CHECK(b.frames == 2048 && b.lookahead_access_units == clock && b.epoch == epoch + format);
            CHECK(b.object_update_count == 6 && b.object_updates && b.object_zones);
            for (unsigned i = 0; i < 6; ++i) {
                const ooa_ac4_object_update* u = &b.object_updates[i];
                CHECK(u->signal_index == i && u->active && u->sample_offset == 7 && u->ramp_samples == 512);
                CHECK(fabs(u->gain - (i <= 1 ? pow(10., -6./20) : 1.)) < 1e-14);
                CHECK(b.object_zones[i].elevation == (i == 5));
                CHECK(fabs(b.pcm[6*1500+i] - sample[clock][i]) < 3e-9);
            }
            const ooa_slot* s = b.slots;
            CHECK(s[0].kind == OOA_OAMD_BED && s[0].bed_role == OOA_BED_LFE);
            CHECK(s[5].kind == OOA_OAMD_DYNAMIC && !s[5].dynamic_ordinal);
            CHECK(b.object_updates[5].x == 45./62 && b.object_updates[5].y == .5);
            for (unsigned i = 1; i <= 4; ++i) {
                if (format) {
                    CHECK(s[i].kind == OOA_OAMD_ISF && s[i].isf_format == 0);
                    CHECK(s[i].isf_ring == (i <= 3 ? OOA_RING_MIDDLE : OOA_RING_UPPER));
                    CHECK(s[i].isf_number == (i <= 3 ? i : 1));
                } else {
                    const unsigned roles[] = {OOA_BED_LEFT, OOA_BED_RIGHT, OOA_BED_CENTRE, OOA_BED_LEFT_SURROUND};
                    CHECK(s[i].kind == OOA_OAMD_BED && !s[i].bed_instance && s[i].bed_role == roles[i-1]);
                }
            }
            if (!format && capability(OOA_CAP_OAMD_RENDER)) {
                double row[6];
                CHECK(api.ac4_slot_gains(OOA_5_1, s, 6, 4, row, 6) == OOA_OK && row[4] == 1);
            }
            CHECK(api.ac4_finish(r, &b) == OOA_END);
        }
        CHECK(api.ac4_reset(r, epoch) == OOA_OK);
        push(r, bed_51, sizeof(bed_51), &b, clock ? OOA_NEED_INPUT : OOA_OK, sizeof(bed_51));
        if (clock) CHECK(api.ac4_finish(r, &b) == OOA_OK);
        CHECK(b.channel_mode == OOA_AC4_OBJECT_SIGNALS_LFE_FIRST && b.channels == 6 && b.frames == 2048);
        CHECK(b.slots && b.pcm && b.object_update_count == 6 && b.object_updates);
        const unsigned roles[] = {OOA_BED_LFE, OOA_BED_LEFT, OOA_BED_RIGHT, OOA_BED_CENTRE,
                                  OOA_BED_LEFT_SURROUND, OOA_BED_RIGHT_SURROUND};
        for (unsigned i = 0; i < 6; ++i) {
            CHECK(b.slots[i].kind == OOA_OAMD_BED && b.slots[i].bed_role == roles[i]);
            const ooa_ac4_object_update* u = &b.object_updates[i];
            CHECK(u->signal_index == i && fabs(u->gain - pow(10., -(1. + roles[i])/20)) < 1e-14);
            CHECK(fabs(b.pcm[6*1500+i] - sample[clock][i]) < 3e-9);
        }
        api.ac4_destroy(r);
    }
}

static void slot_rows(void) {
    /* Static gains are also usable by a host that supplies its own slots. */
    const ooa_slot bed[] = {
        {.kind = OOA_OAMD_BED, .bed_role = OOA_BED_LEFT},
        {.kind = OOA_OAMD_DYNAMIC, .dynamic_ordinal = 0}
    };
    double row[6];
    CHECK(api.written_size >= END_FIELD(ooa_api_v1, ac4_slot_gains) && api.ac4_slot_gains);
    const ooa_status status = api.ac4_slot_gains(OOA_5_1, bed, 2, 0, row, 6);
    if (!capability(OOA_CAP_OAMD_RENDER)) {
        CHECK(status == OOA_UNSUPPORTED);
        return;
    }
    CHECK(status == OOA_OK && row[0] == 1 && row[1] == 0);
    CHECK(api.ac4_slot_gains(OOA_5_1, NULL, 2, 0, row, 6) == OOA_INVALID_ARGUMENT);
    CHECK(api.ac4_slot_gains(OOA_5_1, bed, 2, 0, NULL, 6) == OOA_INVALID_ARGUMENT);
    CHECK(api.ac4_slot_gains(OOA_5_1, bed, 2, 0, row, 5) == OOA_INVALID_ARGUMENT);
    CHECK(api.ac4_slot_gains(OOA_5_1, bed, 2, 1, row, 6) == OOA_INVALID_ARGUMENT); /* Dynamic. */
    CHECK(api.ac4_slot_gains(OOA_5_1, bed, 2, 2, row, 6) == OOA_INVALID_ARGUMENT);
    CHECK(api.ac4_slot_gains(UINT32_MAX, bed, 2, 0, row, 6) == OOA_INVALID_ARGUMENT);
    CHECK(api.ac4_slot_gains(OOA_BINAURAL, bed, 2, 0, row, 2) == OOA_UNSUPPORTED);

    /* TS 103 448 table 6. Ls folds at 1/sqrt(2) only with both back
       channels in this bed. Another bed's Rb cannot form that pair. */
    ooa_slot surround[] = {
        {.kind = OOA_OAMD_BED, .bed_role = OOA_BED_LEFT_SURROUND},
        {.kind = OOA_OAMD_BED, .bed_role = OOA_BED_LEFT_BACK},
        {.kind = OOA_OAMD_BED, .bed_role = OOA_BED_RIGHT_BACK}
    };
    CHECK(api.ac4_slot_gains(OOA_5_1, surround, 3, 0, row, 6) == OOA_OK);
    CHECK(fabs(row[4] - sqrt(.5)) < 1e-12);
    surround[2].bed_instance = 1;
    CHECK(api.ac4_slot_gains(OOA_5_1, surround, 3, 0, row, 6) == OOA_OK && row[4] == 1);
}

static void check_slots(const ooa_ac4_block* b, int isf) {
    /* Pseudocode 14a rotates 1 2 3 4 to 3 4 1 2. ac4_adaptive_core.plane
       at sample 1500 of one AU, before applying the OAMD mute on track 3. */
    static const double qin[] = {-0.013973428868, 0.007493180223, -0.000768091122,
                                 -0.001170614967, -0.000964939652};
    const unsigned first_fullband = isf ? 0 : 1;
    CHECK(b->written_size >= END_FIELD(ooa_ac4_block, slots) && b->slots);
    CHECK(b->presentation_id_present && b->presentation_id == (isf ? 7u : 0u));
    CHECK(b->channel_mode == (isf ? OOA_AC4_OBJECT_SIGNALS : OOA_AC4_OBJECT_SIGNALS_LFE_FIRST));
    CHECK(b->channels == (isf ? 4u : 5u) && b->frames == 2048 && b->pcm);
    CHECK(b->object_update_count == b->channels && b->object_updates);
    for (unsigned i = 0; i < b->channels; ++i) {
        const ooa_slot* s = &b->slots[i];
        const ooa_ac4_object_update* u = &b->object_updates[i];
        CHECK(u->signal_index == i && u->sample_offset == 7 && u->active);
        CHECK(u->gain == (i == first_fullband ? 0 : 1));
        CHECK(fabs(b->pcm[1500 * b->channels + i] - qin[i + isf]) < 3e-9);
        if (isf) {
            CHECK(s->kind == OOA_OAMD_ISF && s->isf_format == 0);
            CHECK(s->isf_ring == (i < 3 ? OOA_RING_MIDDLE : OOA_RING_UPPER));
            CHECK(s->isf_number == (i < 3 ? i+1 : 1));
        } else if (i < 3) {
            const unsigned roles[] = {OOA_BED_LFE, OOA_BED_LEFT, OOA_BED_CENTRE};
            CHECK(s->kind == OOA_OAMD_BED && s->bed_instance == 0 && s->bed_role == roles[i]);
        } else {
            CHECK(s->kind == OOA_OAMD_DYNAMIC && s->dynamic_ordinal == i - 3);
            CHECK(u->x == (i+1) / 62. && u->y == 12. / 62.);
        }
    }
    if (!capability(OOA_CAP_OAMD_RENDER)) return;
    double row[8];
    if (!isf) {
        const unsigned channels[] = {3, 0, 2};
        for (unsigned i = 0; i < 3; ++i) {
            CHECK(api.ac4_slot_gains(OOA_5_1, b->slots, b->channels, i, row, 6) == OOA_OK);
            for (unsigned j = 0; j < 6; ++j) CHECK(row[j] == (j == channels[i]));
        }
    } else {
        /* TS 103 190-2 A.2.1, SR3100_to_5. The M2 row retains
           negative sends. The LFE column inserted at index 3 is empty. */
        const ooa_status status = api.ac4_slot_gains(OOA_5_1, b->slots, b->channels, 1, row, 6);
        if (!capability(OOA_CAP_ISF)) {
            CHECK(status == OOA_UNSUPPORTED);
            return;
        }
        CHECK(status == OOA_OK && row[3] == 0);
        CHECK(fabs(row[1] + .468291) < 1e-6 && fabs(row[4] - .887032) < 1e-6);
        CHECK(api.ac4_slot_gains(OOA_5_1, b->slots, b->channels, 3, row, 6) == OOA_OK);
        CHECK(row[2] == 0 && row[3] == 0 && fabs(row[5] - .375159) < 1e-6);
        CHECK(api.ac4_slot_gains(OOA_5_1_2_TOP_FRONT, b->slots, b->channels, 3, row, 8) == OOA_UNSUPPORTED);
    }
}

static void full_slots(ooa_ac4_config config) {
    /* fixtures/ac4_adaptive.assigned_full, one AU per test.
       A list of one (C) omits the count field. The dry matrix feeds
       it from L. The wet matrix carries SR7.5.3.0 plus two points. */
    static const uint8_t dry[] = {
        0xac, 0x40, 0x00, 0x30, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x52, 0xe0,
        0x01, 0x15, 0x00, 0x30, 0x40, 0x60, 0x04, 0x00, 0x00, 0x38, 0x01, 0x06,
        0x10, 0x81, 0xce, 0x01, 0x0a, 0xad, 0x8c, 0x26, 0x10, 0xb2, 0xe8, 0x10,
        0xd0, 0xd0, 0x42, 0x10, 0xdc, 0xc8, 0x14, 0x00, 0x7e, 0x1f, 0x3d, 0x48,
        0x30, 0x80, 0x00, 0x20
    };
    static const uint8_t wet[] = {
        0xac, 0x40, 0x00, 0x6a, 0x80, 0x07, 0x73, 0x30, 0x00, 0x02, 0x53, 0xe7,
        0x93, 0x0a, 0x80, 0x18, 0x5a, 0x60, 0x04, 0x00, 0x00, 0xac, 0x04, 0x40,
        0xf7, 0x80, 0x41, 0x84, 0x20, 0x73, 0x80, 0x42, 0xab, 0x63, 0x09, 0x84,
        0x2c, 0xba, 0x04, 0x34, 0x34, 0x10, 0x84, 0x37, 0x32, 0x1f, 0xff, 0xff,
        0xa0, 0xff, 0x70, 0xdc, 0xf8, 0x27, 0xe0, 0x3e, 0x81, 0xf8, 0x0f, 0xa0,
        0x7e, 0x03, 0xe8, 0x1f, 0x80, 0xfa, 0x07, 0xe0, 0x3e, 0x81, 0xf8, 0x0f,
        0xa0, 0x7e, 0x03, 0xe8, 0x1f, 0x34, 0x9c, 0x71, 0x14, 0x04, 0x91, 0x35,
        0x24, 0xee, 0xa5, 0x2d, 0x6f, 0xfa, 0xf5, 0xeb, 0x15, 0x83, 0xd4, 0x83,
        0x21, 0x12, 0x49, 0x24, 0x92, 0x49, 0x26, 0xf8, 0xa7, 0x9b, 0xa2, 0x9e,
        0x00, 0x20
    };
    /* The adaptive Core and Full masks declare two bed signals each:
       L/R in Core, Ls/Rs in Full. Full adds one dynamic difference row. */
    static const uint8_t adaptive[] = {
        0xac, 0x40, 0x00, 0x38, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x53, 0x08,
        0x80, 0x1c, 0x21, 0x01, 0x05, 0x40, 0x0c, 0x12, 0x00, 0x64, 0x04, 0x00,
        0x00, 0x40, 0x08, 0x81, 0xef, 0x04, 0x28, 0x42, 0x17, 0x5c, 0x02, 0x15,
        0x5b, 0x1c, 0xe4, 0x05, 0x08, 0x83, 0xa0, 0x03, 0xf7, 0xdf, 0xff, 0xff,
        0xac, 0xc4, 0x7f, 0xa9, 0x06, 0x42, 0x27, 0xc8, 0xa7, 0x80, 0x00, 0x20
    };
    /* Sample 1500 from direct QMF sums with X[0]=32 on LFE, L[1]=8
       and R[2]=-4. Wet uses the three all-pass impulse responses of
       ac4_ajoc_wet_cli.synthesized_pcm followed by seven scaled pairs. */
    static const double dry_sample[] = {-0.001171758159};
    static const double wet_sample[] = {
        -0.013973428725, -0.000347954230, 0.000297727849, 0.000148500761,
        -0.000087717587, -0.000072296400, -0.000175435173, -0.000144592801,
        -0.000263152760, -0.000216889201, -0.000350870346, -0.000289185601,
        -0.000438587933, -0.000361482002, -0.000526305519, -0.000433778402,
        -0.000614023106, -0.000506074803
    };
    static const double adaptive_sample[] = {-0.013973428725, -0.001171758159, -0.000965881983, -0.000205876176};
    static const struct {
        uint32_t mode;
        const uint8_t* data;
        uint32_t size, channels;
        const double* sample;
    } cases[] = {
        {OOA_AC4_AJOC_OBJECTS, dry, sizeof(dry), 1, dry_sample},
        {OOA_AC4_AJOC_WET, wet, sizeof(wet), 18, wet_sample},
        {OOA_AC4_AJOC_ADAPTIVE, adaptive, sizeof(adaptive), 4, adaptive_sample}
    };
    for (unsigned k = 0; k < sizeof(cases) / sizeof(*cases); ++k) {
        ooa_ac4_block b = {.struct_size = sizeof(b)};
        config.required_flags = cases[k].mode;
        ooa_ac4_reader* r = create(config, OOA_OK);
        push(r, cases[k].data, cases[k].size, &b, OOA_UNSUPPORTED, 0);
        api.ac4_destroy(r);

        config.required_flags |= OOA_AC4_AJOC_BIND_SLOTS;
        r = create(config, OOA_OK);
        b.struct_size = END_FIELD(ooa_ac4_block, object_anchors);
        push(r, cases[k].data, cases[k].size, &b, OOA_ABI_MISMATCH, 0);
        b.struct_size = sizeof(b);
        push(r, cases[k].data, cases[k].size, &b, OOA_NEED_INPUT, cases[k].size);
        CHECK(api.ac4_finish(r, &b) == OOA_OK && b.written_size >= END_FIELD(ooa_ac4_block, slots));
        CHECK(b.slots && b.channels == cases[k].channels && b.pcm && b.frames == 2048);
        CHECK(b.object_updates && b.object_update_count == b.channels);
        const unsigned lfe = cases[k].mode != OOA_AC4_AJOC_OBJECTS;
        CHECK(b.channel_mode == (lfe ? OOA_AC4_OBJECT_SIGNALS_LFE_FIRST : OOA_AC4_OBJECT_SIGNALS));
        for (unsigned i = 0; i < b.channels; ++i) {
            const ooa_ac4_object_update* u = &b.object_updates[i];
            CHECK(u->signal_index == i && u->sample_offset == 53 && u->active && u->gain == (i != lfe));
            CHECK(fabs(b.pcm[1500*b.channels + i] - cases[k].sample[i]) < 3e-9);
        }
        const ooa_slot* s = b.slots;
        if (lfe) CHECK(s[0].kind == OOA_OAMD_BED && s[0].bed_role == OOA_BED_LFE);
        if (cases[k].mode == OOA_AC4_AJOC_OBJECTS) {
            CHECK(s[0].kind == OOA_OAMD_BED && s[0].bed_role == OOA_BED_CENTRE);
        } else if (cases[k].mode == OOA_AC4_AJOC_WET) {
            for (unsigned i = 1; i <= 15; ++i) {
                CHECK(s[i].kind == OOA_OAMD_ISF && s[i].isf_format == 4);
                CHECK(s[i].isf_ring == (i <= 7 ? OOA_RING_MIDDLE : i <= 12 ? OOA_RING_UPPER : OOA_RING_LOWER));
                CHECK(s[i].isf_number == (i <= 7 ? i : i <= 12 ? i-7 : i-12));
            }
            CHECK(s[16].kind == OOA_OAMD_DYNAMIC && s[16].dynamic_ordinal == 0);
            CHECK(s[17].kind == OOA_OAMD_DYNAMIC && s[17].dynamic_ordinal == 1);
            if (capability(OOA_CAP_ISF)) {
                double row[6];
                CHECK(api.ac4_slot_gains(OOA_5_1, s, b.channels, 15, row, 6) == OOA_OK && row[3] == 0);
            }
        } else {
            CHECK(s[1].kind == OOA_OAMD_BED && s[1].bed_role == OOA_BED_LEFT_SURROUND);
            CHECK(s[2].kind == OOA_OAMD_BED && s[2].bed_role == OOA_BED_RIGHT_SURROUND);
            CHECK(s[3].kind == OOA_OAMD_DYNAMIC && s[3].dynamic_ordinal == 0);
        }
        CHECK(api.ac4_finish(r, &b) == OOA_END);
        api.ac4_destroy(r);
    }
}

static void ajoc_slots(ooa_ac4_config config) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_AJOC_SLOTS};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    config.required_flags = OOA_AC4_AJOC_ADAPTIVE_CORE | OOA_AC4_AJOC_BIND_SLOTS;
    if (api.abi_minor < 109) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(config, OOA_UNSUPPORTED);
        return;
    }
    slot_rows();
    CHECK(api.query_capability(&q, &info) == OOA_OK);
    CHECK(info.supported == (unsigned)capability(OOA_CAP_AC4_AJOC_ADAPTIVE_CORE));
    if (!info.supported) {
        create(config, OOA_UNSUPPORTED);
        return;
    }
    config.required_flags = OOA_AC4_AJOC_BIND_SLOTS;
    create(config, OOA_INVALID_ARGUMENT);
    config.required_flags |= OOA_AC4_AJOC_CORE;
    create(config, OOA_INVALID_ARGUMENT);
    full_slots(config);

    /* ac4_presentations.multiplex(0, 13, ...) with assigned_packet(4,
       True, 0, bed_list(4, 0, 2), 2) and assigned_packet(4, False, 0,
       isf_config(0), 4), in presentation IDs 0 and 7 respectively. */
    static const uint8_t packet[] = {
        0xac, 0x40, 0x00, 0x98, 0x80, 0x07, 0x68, 0x31, 0x80, 0x00, 0x04, 0xc6,
        0x70, 0x00, 0x23, 0x53, 0x18, 0x20, 0x58, 0x92, 0xa9, 0x0d, 0x18, 0x93,
        0x80, 0x00, 0x18, 0x40, 0x00, 0x60, 0xdc, 0x64, 0x04, 0x00, 0x00, 0x78,
        0x08, 0x81, 0xef, 0x04, 0x28, 0x42, 0x17, 0x5c, 0x02, 0x15, 0x5b, 0x08,
        0x50, 0x84, 0x2c, 0xba, 0x04, 0x34, 0x34, 0x39, 0xc8, 0x0a, 0x11, 0x22,
        0x19, 0x3c, 0x8a, 0x64, 0xf0, 0x7d, 0x00, 0x1f, 0x8f, 0xa7, 0xcb, 0xe3,
        0xf9, 0xff, 0xff, 0xfd, 0x66, 0x20, 0xf8, 0xbd, 0x48, 0x32, 0x7e, 0x8a,
        0x79, 0xf6, 0x29, 0xe7, 0xc8, 0xa7, 0x9e, 0xe2, 0x9e, 0x7a, 0x8a, 0x78,
        0x00, 0x20, 0x64, 0x04, 0x00, 0x00, 0x66, 0x10, 0xa1, 0x08, 0x5d, 0x70,
        0x08, 0x55, 0x6c, 0x21, 0x42, 0x10, 0xb2, 0xe8, 0x10, 0xd0, 0xd0, 0xe7,
        0x20, 0x22, 0x24, 0x83, 0xe8, 0x00, 0xfc, 0x7d, 0x3e, 0x5f, 0x1f, 0xcf,
        0xff, 0xff, 0xeb, 0x31, 0x07, 0xc5, 0xea, 0x41, 0x9f, 0xa2, 0x9e, 0x7d,
        0x8a, 0x79, 0xf2, 0x29, 0xe7, 0xb8, 0xa7, 0x9e, 0xa2, 0x9e, 0x00, 0x20
    };
    const uint32_t core = OOA_AC4_PRESENTATION_ID | OOA_AC4_AJOC_ADAPTIVE_CORE;
    config.presentation = 0;
    /* An ABI 1.108 Full reader still consumes the matrix inputs and
       receives only its requested prefix, with no Core slot storage. */
    ooa_ac4_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_ac4_block, object_anchors);
    config.required_flags = OOA_AC4_PRESENTATION_ID | OOA_AC4_AJOC_ADAPTIVE;
    ooa_ac4_reader* reader = create(config, OOA_OK);
    push(reader, packet, sizeof(packet), &b, OOA_NEED_INPUT, sizeof(packet));
    CHECK(api.ac4_finish(reader, &b) == OOA_OK && b.channels == 6 && b.frames == 2048);
    CHECK(b.written_size == b.struct_size && b.required_size >= END_FIELD(ooa_ac4_block, slots));
    guard(&b, END_FIELD(ooa_ac4_block, object_anchors));
    api.ac4_destroy(reader);

    b.struct_size = sizeof(b);
    config.required_flags = core | OOA_AC4_AJOC_QIN_ORDER;
    reader = create(config, OOA_OK);
    push(reader, packet, sizeof(packet), &b, OOA_UNSUPPORTED, 0);
    api.ac4_destroy(reader);
    config.required_flags = core | OOA_AC4_AJOC_BIND_SLOTS;
    reader = create(config, OOA_OK);
    push(reader, packet, sizeof(packet), &b, OOA_UNSUPPORTED, 0);
    api.ac4_destroy(reader);

    config.required_flags |= OOA_AC4_AJOC_QIN_ORDER;
    reader = create(config, OOA_OK);
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_ac4_block, object_anchors); /* ABI 1.108 */
    push(reader, packet, sizeof(packet), &b, OOA_ABI_MISMATCH, 0);
    guard(&b, END_FIELD(ooa_ac4_block, object_anchors));
    b.struct_size = sizeof(b);
    push(reader, packet, sizeof(packet), &b, OOA_NEED_INPUT, sizeof(packet));
    b.struct_size = END_FIELD(ooa_ac4_block, slots) - 1;
    CHECK(api.ac4_finish(reader, &b) == OOA_ABI_MISMATCH);
    b.struct_size++;
    CHECK(api.ac4_finish(reader, &b) == OOA_OK);
    check_slots(&b, 0);
    CHECK(api.ac4_finish(reader, &b) == OOA_END);
    api.ac4_destroy(reader);

    /* Cross-check both programs after draining and changing selection.
       The borrowed rows and PCM belong to their respective queued blocks. */
    ooa_ac4_config entries[] = {config, config};
    entries[1].presentation = 7;
    ooa_array configs = {entries, 2, sizeof(config)};
    ooa_ac4_playback* player;
    CHECK(api.ac4_playback_create(configs, &player) == OOA_OK);
    ooa_ac4_interval interval = {.struct_size = sizeof(interval)};
    uint32_t used;
    CHECK(api.ac4_playback_push(player, packet, sizeof(packet), &used, &interval) == OOA_NEED_INPUT);
    CHECK(used == sizeof(packet) && api.ac4_playback_finish(player, &interval) == OOA_OK);
    CHECK(interval.blocks.count == 2 && interval.blocks.stride >= END_FIELD(ooa_ac4_block, slots));
    const uint8_t* p = interval.blocks.data;
    CHECK(api.ac4_playback_select(player, 7) == OOA_OK);
    check_slots((const ooa_ac4_block*)(p + interval.blocks.stride), 1);
    check_slots((const ooa_ac4_block*)p, 0);
    CHECK(api.ac4_playback_finish(player, &interval) == OOA_END);
    api.ac4_playback_destroy(player);
}
#endif

#if OOA_ABI_MINOR >= 115
/* Direct cosine sums for the long-window SIMPLE spectra from
   fixtures.ac4_direct.dual_bed. Integrate the Table 186 Kaiser
   kernel at angular midpoints, then overlap two equal-length AUs. */
static void check_dual_bed(const ooa_ac4_block* b, unsigned au) {
    enum { n = 2048, width = 19 };
    CHECK(b->channels == width && b->frames == n && b->channel_mode == OOA_AC4_OBJECT_SIGNALS_DUAL_LFE_FIRST);
    CHECK(b->pcm && b->slots && b->object_updates && b->object_update_count == width);
    CHECK(b->access_unit == au && b->start_sample == n * au && b->independent == !au);
    const unsigned roles[] = {OOA_BED_LFE, OOA_BED_LFE2, OOA_BED_LEFT, OOA_BED_RIGHT, OOA_BED_CENTRE,
                              OOA_BED_LEFT_SURROUND, OOA_BED_RIGHT_SURROUND};
    const unsigned attenuation[] = {4, 7, 1, 2, 3, 5, 6};
    for (unsigned i = 0; i < width; ++i) {
        const ooa_slot* slot = b->slots + i;
        const ooa_ac4_object_update* u = b->object_updates + i;
        CHECK(u->signal_index == i && u->sample_offset == (au ? 23u : 7u) && u->active && u->ramp_samples == 512);
        if (i < 7) {
            CHECK(slot->kind == OOA_OAMD_BED && !slot->bed_instance && slot->bed_role == roles[i]);
            CHECK(fabs(u->gain - pow(10., -(double)attenuation[i]/20)) < 1e-14);
        } else {
            CHECK(slot->kind == OOA_OAMD_DYNAMIC && slot->dynamic_ordinal == i-7 && u->gain == 1);
        }
    }
    const double pi = acos(-1.);
    double window[n], sum = 0;
    for (unsigned i = 0; i <= n; ++i) {
        const double x = 2. * i / n - 1, alpha = 3 * pi * sqrt(1 - x*x);
        for (unsigned j = 0; j < 32; ++j) sum += exp(alpha * cos(pi * (j + .5) / 32));
        if (i < n) window[i] = sum;
    }
    for (unsigned i = 0; i < n; ++i) window[i] = sqrt(window[i] / sum);
    const double full[] = {8, -4, 16, -2, 1, -.25, .125};
    for (unsigned i = 0; i < width; ++i) {
        const unsigned bin = i == 0 ? 0 : i == 1 ? 2 : 1 + (i-2) % 7;
        const double level = i == 0 ? 32 : i == 1 ? -16 : ldexp(full[bin-1], -(int)((i-2)/7));
        for (unsigned t = 0; t < n; ++t) {
            const double phase = pi / n * (t + .5 + n/2);
            double value = window[t] * cos(phase * (bin + .5));
            if (au) value += window[n-1-t] * cos((phase + pi) * (bin + .5));
            CHECK(fabs(b->pcm[t * width + i] - value * level / n) < 2e-9);
        }
    }
    if (capability(OOA_CAP_OAMD_RENDER)) {
        // Only one subwoofer in this target. Each row reaches it at
        // unity, independently of the two original signals and gains.
        for (unsigned i = 0; i < 2; ++i) {
            double gains[6];
            CHECK(api.ac4_slot_gains(OOA_5_1, b->slots, width, i, gains, 6) == OOA_OK);
            for (unsigned k = 0; k < 6; ++k) CHECK(gains[k] == (k == 3));
        }
    }
}

static void direct_dual_lfe(ooa_ac4_config config, unsigned enabled) {
    const uint32_t direct = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD;
    const uint32_t base = direct | OOA_AC4_DIRECT_LFE | OOA_AC4_DIRECT_BIND_SLOTS;
    const uint32_t dual = OOA_AC4_DIRECT_DUAL_LFE;
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_DIRECT_LFE, .required_flags = dual};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    config.required_flags = base | dual;
    if (api.abi_minor < 115) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(config, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    q.required_flags |= OOA_AC4_DIRECT_LFE;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!enabled) {
        create(config, OOA_UNSUPPORTED);
        return;
    }
    config.required_flags = direct | dual | OOA_AC4_DIRECT_LFE;
    create(config, OOA_INVALID_ARGUMENT);
    config.required_flags = direct | dual | OOA_AC4_DIRECT_BIND_SLOTS;
    create(config, OOA_INVALID_ARGUMENT);

    /* dual_bed(0/1, extra=(5,5,2), slots=(6,4,2,5,3)). A group
       mask, then the equivalent individual mask. The dependent AU
       retains all gains and moves the update to sample 23. */
    static const uint8_t start[] = {
        0xac, 0x40, 0x00, 0xb1, 0x80, 0x07, 0x73, 0x70, 0x00, 0x02, 0x4c, 0x34,
        0xd9, 0x07, 0x9f, 0x12, 0x3a, 0x48, 0xc9, 0x1e, 0x14, 0x70, 0x30, 0x03,
        0x05, 0xc0, 0x64, 0x06, 0x81, 0x00, 0x32, 0x05, 0x00, 0x60, 0x04, 0x00,
        0xce, 0x72, 0x02, 0x07, 0x81, 0x00, 0x22, 0x04, 0x80, 0x98, 0x14, 0x02,
        0xa6, 0xd7, 0xe7, 0x9b, 0x1f, 0x9e, 0x6b, 0x7e, 0x79, 0xa9, 0xf9, 0xe6,
        0x97, 0xe7, 0x9a, 0x1f, 0x9e, 0x67, 0x7e, 0x79, 0x99, 0xf9, 0xe6, 0x57,
        0xe7, 0x99, 0x1f, 0x9e, 0x63, 0x7e, 0x79, 0x89, 0xf9, 0xe0, 0x00, 0x2a,
        0x01, 0x0a, 0x10, 0x86, 0xa5, 0xc0, 0x86, 0xc5, 0x82, 0x14, 0x21, 0x0a,
        0xad, 0x01, 0x0b, 0x2e, 0x04, 0x21, 0x0b, 0xad, 0x80, 0x00, 0x20, 0x00,
        0x12, 0x08, 0x48, 0x42, 0x15, 0x59, 0x02, 0x16, 0x5b, 0x00, 0x00, 0x20,
        0x00, 0x18, 0x22, 0x05, 0x3a, 0x02, 0x12, 0x10, 0x86, 0x86, 0x80, 0x86,
        0xe6, 0x40, 0x00, 0x20, 0x00, 0x2a, 0x01, 0x0a, 0x10, 0x86, 0x86, 0x40,
        0x86, 0xe6, 0x02, 0x14, 0x21, 0x0d, 0x8a, 0x81, 0x0b, 0xad, 0x04, 0x21,
        0x0d, 0x4b, 0x00, 0x00, 0x20, 0x00, 0x20, 0x22, 0x07, 0xbc, 0x02, 0x12,
        0x10, 0x85, 0xd7, 0x00, 0x85, 0x56, 0xc2, 0x10, 0x85, 0x97, 0x40, 0x00,
        0x20
    };
    static const uint8_t next[] = {
        0xac, 0x40, 0x00, 0x90, 0x80, 0x17, 0x53, 0x70, 0x00, 0x00, 0x4c, 0x24,
        0xdb, 0x00, 0x3f, 0x1e, 0x24, 0x34, 0x90, 0x92, 0x1c, 0x28, 0x60, 0x60,
        0x06, 0x03, 0x00, 0xc8, 0x0d, 0x02, 0x00, 0x64, 0x0a, 0x00, 0x60, 0x04,
        0x00, 0xcf, 0x72, 0x02, 0x92, 0x49, 0x26, 0x66, 0x66, 0x66, 0x66, 0x66,
        0x60, 0x00, 0x2a, 0x01, 0x0a, 0x10, 0x86, 0xa5, 0xc0, 0x86, 0xc5, 0x82,
        0x14, 0x21, 0x0a, 0xad, 0x01, 0x0b, 0x2e, 0x04, 0x21, 0x0b, 0xad, 0x80,
        0x00, 0x20, 0x00, 0x12, 0x08, 0x48, 0x42, 0x15, 0x59, 0x02, 0x16, 0x5b,
        0x00, 0x00, 0x20, 0x00, 0x18, 0x22, 0x05, 0x3a, 0x02, 0x12, 0x10, 0x86,
        0x86, 0x80, 0x86, 0xe6, 0x40, 0x00, 0x20, 0x00, 0x2a, 0x01, 0x0a, 0x10,
        0x86, 0x86, 0x40, 0x86, 0xe6, 0x02, 0x14, 0x21, 0x0d, 0x8a, 0x81, 0x0b,
        0xad, 0x04, 0x21, 0x0d, 0x4b, 0x00, 0x00, 0x20, 0x00, 0x20, 0x22, 0x07,
        0xbc, 0x02, 0x12, 0x10, 0x85, 0xd7, 0x00, 0x85, 0x56, 0xc2, 0x10, 0x85,
        0x97, 0x40, 0x00, 0x20
    };
    static const uint8_t unassigned[] = {
        0xac, 0x40, 0x00, 0x38, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x41, 0xa3,
        0x98, 0x73, 0x80, 0x00, 0x18, 0x0c, 0x01, 0x80, 0x30, 0x60, 0x04, 0x00,
        0xce, 0x72, 0x02, 0x0a, 0x1b, 0x5f, 0x9e, 0x05, 0x0d, 0x8f, 0xcf, 0x00,
        0x00, 0x10, 0x22, 0x07, 0xbc, 0x08, 0x42, 0x17, 0x5c, 0x00, 0x00, 0x20,
        0x00, 0x10, 0x22, 0x07, 0xbc, 0x08, 0x42, 0x15, 0x5b, 0x00, 0x00, 0x20
    };
    ooa_ac4_block b = {.struct_size = sizeof(b)};
    config.required_flags = base;
    ooa_ac4_reader* r = create(config, OOA_OK);
    push(r, start, sizeof(start), &b, OOA_UNSUPPORTED, 0);
    api.ac4_destroy(r);
    config.required_flags |= dual;
    r = create(config, OOA_OK);
    // Two independent b_lfe flags provide no LFE2 identity.
    push(r, unassigned, sizeof(unassigned), &b, OOA_UNSUPPORTED, 0);
    CHECK(api.ac4_reset(r, epoch) == OOA_OK);
    push(r, start, sizeof(start), &b, OOA_OK, sizeof(start));
    check_dual_bed(&b, 0);
    push(r, next, sizeof(next), &b, OOA_OK, sizeof(next));
    check_dual_bed(&b, 1);
    CHECK(api.ac4_finish(r, &b) == OOA_END);
    api.ac4_destroy(r);
}
#endif

#if OOA_ABI_MINOR >= 119
static void wide_objects(ooa_ac4_config config) {
    const uint32_t direct = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD;
    const uint32_t wide = OOA_AC4_WIDE_OBJECTS;
    const struct { uint32_t feature, mode; } modes[] = {
        {OOA_CAP_AC4_DIRECT_SLOTS, direct | OOA_AC4_DIRECT_BIND_SLOTS},
        {OOA_CAP_AC4_AJOC_SLOTS, OOA_AC4_AJOC_WET | OOA_AC4_AJOC_BIND_SLOTS}
    };
    ooa_capability_query q = {.struct_size = sizeof(q), .required_flags = wide};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    for (unsigned i = 0; i < 2; ++i) {
        q.feature = modes[i].feature;
        config.required_flags = wide | modes[i].mode;
        if (api.abi_minor < 119) {
            CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
            create(config, OOA_UNSUPPORTED);
            continue;
        }
        const int enabled = capability(q.feature);
        CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == (uint32_t)enabled);
        ooa_ac4_reader* reader = create(config, enabled ? OOA_OK : OOA_UNSUPPORTED);
        if (reader) api.ac4_destroy(reader);
    }
    if (api.abi_minor < 119) return;
    q.feature = OOA_CAP_AC4_DIRECT_LFE;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    config.required_flags = wide | direct;
    create(config, OOA_INVALID_ARGUMENT);
    config.required_flags = wide | OOA_AC4_AJOC_BIND_SLOTS | OOA_AC4_AJOC_ADAPTIVE_CORE;
    create(config, OOA_INVALID_ARGUMENT);
}
#endif

#if OOA_ABI_MINOR >= 125
static void layout_trim(ooa_ac4_config config, unsigned enabled) {
    const uint32_t direct = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD;
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_OAMD,
                              .required_flags = OOA_AC4_OAMD_LAYOUT_TRIM};
    ooa_capability_info info = {.struct_size = sizeof(info)};
#if OOA_ABI_MINOR >= 127
    q.required_flags |= OOA_AC4_BIND_ZONES;
    if (api.abi_minor >= 127) {
        CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    } else {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    }
    q.required_flags = OOA_AC4_OAMD_LAYOUT_TRIM;
#endif
    config.required_flags = direct | OOA_AC4_OAMD_LAYOUT_TRIM;
    config.trim_layout = OOA_STEREO;
    if (api.abi_minor < 125) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(config, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    if (!enabled) {
        create(config, OOA_UNSUPPORTED);
        return;
    }
    config.struct_size = END_FIELD(ooa_ac4_config, trim_layout) - 1;
    create(config, OOA_ABI_MISMATCH);
    config.struct_size = sizeof(config);
    config.trim_layout = OOA_BINAURAL;
    create(config, OOA_UNSUPPORTED);
    config.trim_layout = OOA_LAYOUT_CUSTOM;
    create(config, OOA_INVALID_ARGUMENT);
    config.trim_layout = OOA_STEREO;
    config.required_flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_OAMD_LAYOUT_TRIM;
    create(config, OOA_INVALID_ARGUMENT);

    /* ac4_objects_cli.frame(1, 0), Y=0.5, Z=0, no trim declaration.
       The old prefix and full-size input with nonzero former padding
       retain unity. Explicit stereo trim gives -4.5 * 5/6 dB. */
    static const uint8_t packet[] = {
        0xac, 0x40, 0x00, 0x1d, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x56,
        0x8c, 0x66, 0x00, 0xc0, 0x28, 0x08, 0x60, 0x04, 0x00, 0xc8, 0x80,
        0x20, 0x3e, 0x0c, 0x00, 0x08, 0x20, 0x88, 0x1c, 0xe0, 0x00, 0x20
    };
    float raw[2048];
    for (unsigned i = 0; i < 3; ++i) {
        config.struct_size = i ? sizeof(config) : END_FIELD(ooa_ac4_config, presentation);
        config.required_flags = direct | (i == 2 ? OOA_AC4_OAMD_LAYOUT_TRIM : 0);
        ooa_ac4_reader* r = create(config, OOA_OK);
        CHECK(api.ac4_reset(r, epoch + 1) == OOA_OK);
        ooa_ac4_block b = {.struct_size = END_FIELD(ooa_ac4_block, object_updates)};
        push(r, packet, sizeof(packet), &b, OOA_OK, sizeof(packet));
        CHECK(b.frames == 2048 && b.channels == 1 && b.object_update_count == 1);
        CHECK(fabs(b.object_updates[0].gain - (i == 2 ? pow(10., -3.75 / 20) : 1)) < 1e-14);
        if (!i) memcpy(raw, b.pcm, sizeof(raw));
        else CHECK(!memcmp(raw, b.pcm, sizeof(raw)));
        api.ac4_destroy(r);
    }
}
#endif

#if OOA_ABI_MINOR >= 129
static void screen_trim(ooa_ac4_config config, unsigned enabled) {
    const uint32_t flags = OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD | OOA_AC4_BIND_ZONES |
                           OOA_AC4_BIND_DIVERGENCE | OOA_AC4_BIND_WIDTH | OOA_AC4_BIND_ANCHORS |
                           OOA_AC4_OAMD_LAYOUT_TRIM;
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_AC4_OAMD,
                              .required_flags = OOA_AC4_OAMD_SCREEN_TRIM};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    const ooa_ac4_screen screen = {.75, .625, .5, .375};
    config.trim_layout = OOA_5_1_4;
    config.trim_screen = screen;
    config.required_flags = flags | OOA_AC4_OAMD_SCREEN_TRIM;
    if (api.abi_minor < 129) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(config, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    if (!enabled) {
        create(config, OOA_UNSUPPORTED);
        return;
    }

    ooa_ac4_config bad = config;
    bad.struct_size = END_FIELD(ooa_ac4_config, trim_screen) - 1;
    create(bad, OOA_ABI_MISMATCH);
    bad = config;
    bad.required_flags &= ~OOA_AC4_BIND_ANCHORS;
    create(bad, OOA_INVALID_ARGUMENT);
    bad = config;
    bad.required_flags &= ~OOA_AC4_OAMD_LAYOUT_TRIM;
    create(bad, OOA_INVALID_ARGUMENT);
    bad = config;
    bad.trim_screen.width_ratio = .501;
    create(bad, OOA_INVALID_ARGUMENT);
    bad.trim_screen.width_ratio = NAN;
    create(bad, OOA_INVALID_ARGUMENT);

    /* ac4_direct_qmf.direct(1, 0, 13) with a full-strength screen
       anchor and snap at (0, 0, 0). The old layout-only prefix and
       an unrequested tail both leave the playback screen unknown. */
    static const uint8_t packet[] = {
        0xac, 0x40, 0x00, 0x21, 0x80, 0x07, 0x73, 0x10, 0x00, 0x02, 0x56, 0x8c,
        0x66, 0x00, 0xc0, 0x40, 0x09, 0x64, 0x04, 0x00, 0xce, 0x02, 0x00, 0x80,
        0x04, 0x14, 0x0b, 0xc0, 0x00, 0x0a, 0x21, 0x08, 0x5d, 0x70, 0x00, 0x00, 0x20
    };
    ooa_ac4_block b = {.struct_size = END_FIELD(ooa_ac4_block, object_anchors)};
    bad.required_flags = flags;
    for (unsigned i = 0; i < 2; ++i) {
        bad.struct_size = i ? sizeof(bad) : END_FIELD(ooa_ac4_config, trim_layout);
        ooa_ac4_reader* r = create(bad, OOA_OK);
        push(r, packet, sizeof(packet), &b, OOA_UNSUPPORTED, 0);
        api.ac4_destroy(r);
    }

    /* Mixed prefix lengths with a common stride. The second reader
       alone requests a screen, so its entire record must be present. */
    ooa_ac4_config records[] = {bad, config};
    records[0].struct_size = END_FIELD(ooa_ac4_config, trim_layout);
    records[0].required_flags |= OOA_AC4_PRESENTATION_ID;
    records[1].required_flags |= OOA_AC4_PRESENTATION_ID;
    records[1].presentation = 7;
    ooa_array programs = {records, 2, sizeof(config)};
    ooa_ac4_playback* p = NULL;
    records[1].struct_size = records[0].struct_size;
    CHECK(api.ac4_playback_create(programs, &p) == OOA_ABI_MISMATCH && !p);
    records[1].struct_size = sizeof(config);
    CHECK(api.ac4_playback_create(programs, &p) == OOA_OK && p);
    api.ac4_playback_destroy(p);

    /* Mapped point (.5, 0, .625). Default attenuation and panning
       each evaluate that position, using the delivered gain once. */
    ooa_ac4_reader* r = create(config, OOA_OK);
    CHECK(api.ac4_reset(r, epoch + 1) == OOA_OK);
    push(r, packet, sizeof(packet), &b, OOA_OK, sizeof(packet));
    CHECK(b.epoch == epoch + 1 && b.object_update_count == 1 && b.object_anchors);
    const ooa_ac4_object_update* u = b.object_updates;
    const double gain = pow(10., -1.5 * (.625 - .2) / .8 / 20), angle = .625 * acos(-1.) / 2;
    CHECK(u && !u->x && !u->y && !u->z && fabs(u->gain - gain) < 1e-14);
    double v[10];
    CHECK(api.ac4_anchor_gains(config.trim_layout, u, b.object_zones, *b.object_divergence, b.object_widths,
                               b.object_anchors, &screen, v, 10) == OOA_OK);
    const double upper = gain * sin(angle) / sqrt(2.);
    const double expected[] = {0, 0, gain * cos(angle), 0, 0, 0, upper, upper, 0, 0};
    for (unsigned i = 0; i < 10; ++i) CHECK(fabs(v[i] - expected[i]) < 1e-13);
    api.ac4_destroy(r);
}
#endif

#if OOA_ABI_MINOR >= 133
static void main_groups(ooa_ac4_config config) {
    if (api.abi_minor < 133) return;
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_AC4_MAIN_GROUPS};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    CHECK(api.query_capability(&query, &info) == OOA_OK);
    config.required_flags = OOA_AC4_AJOC_MAIN | OOA_AC4_GROUPED_CHANNELS;
    create(config, OOA_INVALID_ARGUMENT);
    config.required_flags |= OOA_AC4_AJOC_BIND_SLOTS;
    ooa_ac4_reader* r = create(config, info.supported ? OOA_OK : OOA_UNSUPPORTED);
    if (!r) return;

    /* fixtures.ac4_main.unit, index 12. Mono C at -6 dB, two direct
       objects at 0 dB. The first two signals share spectral bin 1. */
    static const uint8_t frame[] = {
        0xac, 0x40, 0x00, 0x34, 0x80, 0x07, 0x30, 0x23, 0x38, 0x00, 0x00, 0x89,
        0x62, 0xab, 0x8a, 0x38, 0x00, 0x02, 0x00, 0x80, 0x12, 0x03, 0x00, 0x60,
        0x04, 0x98, 0x00, 0x00, 0x08, 0x20, 0x84, 0xba, 0xe0, 0x00, 0x20, 0xce,
        0x72, 0x02, 0x84, 0x64, 0xf2, 0x19, 0x93, 0xc0, 0x00, 0x10, 0x30, 0x40,
        0x97, 0x5c, 0x02, 0x55, 0x6c, 0x00, 0x00, 0x20
    };
    ooa_ac4_block b = {.struct_size = END_FIELD(ooa_ac4_block, channel_signal_mask)};
    push(r, frame, sizeof(frame), &b, OOA_NEED_INPUT, sizeof(frame));
    --b.struct_size;
    CHECK(api.ac4_finish(r, &b) == OOA_ABI_MISMATCH);
    ++b.struct_size;
    CHECK(api.ac4_finish(r, &b) == OOA_OK);
    CHECK(b.frames == 400 && b.lookahead_access_units == 3 && b.channels == 3 && b.pcm);
    CHECK(b.channel_signal_mask == 1);
    CHECK(b.slots && b.slots[0].kind == OOA_OAMD_BED && b.slots[0].bed_role == OOA_BED_CENTRE);
    CHECK(b.slots[2].kind == OOA_OAMD_DYNAMIC && b.slots[2].dynamic_ordinal == 1);
    CHECK(b.object_update_count == 3 && b.object_updates);
    CHECK(!b.object_updates[0].sample_offset && b.object_updates[0].gain == 1);
    CHECK(b.object_updates[1].sample_offset == 7 && b.object_updates[1].ramp_samples == 512);
    /* Direct sums from ac4_adaptive_core.plane(track, 12, (0,)). */
    CHECK(fabs(b.pcm[3*187] - .00838507105032) < 4e-9);
    CHECK(fabs(b.pcm[3*187+1] - .01673041627505) < 4e-9);
    CHECK(fabs(b.pcm[3*187+2] + .00535887447428) < 4e-9);
    CHECK(api.ac4_finish(r, &b) == OOA_END);
    api.ac4_destroy(r);
}
#endif

int main(int argc, char** argv) {
    CHECK(argc == 2 && (!strcmp(argv[1], "0") || !strcmp(argv[1], "1")));
    const unsigned enabled = argv[1][0] == '1';
    CHECK(ooa_get_api(OOA_ABI_MAJOR, 66, sizeof(api), &api) == OOA_OK);
    CHECK(api.abi_minor >= 66 && api.written_size >= END_FIELD(ooa_api_v1, ac4_diagnostic));
    CHECK(api.ac4_create && api.ac4_destroy && api.ac4_push && api.ac4_finish && api.ac4_reset && api.ac4_diagnostic);
    static const struct { uint32_t feature, flags; } profiles[] = {
        {OOA_CAP_AC4_ASF, 0},
        {OOA_CAP_AC4_ASF_MULTICHANNEL, OOA_AC4_ASF_MULTICHANNEL},
        {OOA_CAP_AC4_ASF_SEVEN_CHANNELS, OOA_AC4_ASF_SEVEN_CHANNELS},
        {OOA_CAP_AC4_DIRECT_OBJECTS, OOA_AC4_DIRECT_OBJECTS},
        {OOA_CAP_AC4_OAMD, OOA_AC4_DIRECT_OBJECTS | OOA_AC4_BIND_OAMD},
        {OOA_CAP_AC4_AJOC_CORE, OOA_AC4_AJOC_CORE}
    };
    ooa_capability_info info = {.struct_size = sizeof(info)};
    ooa_ac4_config config = {.struct_size = sizeof(config), .input_mode = OOA_BYTE_STREAM, .epoch = epoch};
    for (unsigned i = 0; i < sizeof(profiles) / sizeof(*profiles); ++i) {
        ooa_capability_query query = {.struct_size = sizeof(query), .feature = profiles[i].feature};
        CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
        if (profiles[i].flags) {
            query.required_flags = profiles[i].flags;
            CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
        }
        if (!enabled) {
            config.required_flags = profiles[i].flags;
            create(config, OOA_UNSUPPORTED);
        }
    }
#if OOA_ABI_MINOR >= 79
    refined_position(config, enabled);
#endif
#if OOA_ABI_MINOR >= 84
    high_rate(config, enabled);
#endif
#if OOA_ABI_MINOR >= 85
    presentations(config, enabled);
#endif
#if OOA_ABI_MINOR >= 88
    grouped_channels(config, enabled);
#endif
#if OOA_ABI_MINOR >= 89
    embedded_presentations(config, enabled);
#endif
#if OOA_ABI_MINOR >= 90
    object_widths(config, enabled);
#endif
#if OOA_ABI_MINOR >= 91
    object_anchors(config, enabled);
#endif
#if OOA_ABI_MINOR >= 102
    direct_lfe(config, enabled);
#endif
#if OOA_ABI_MINOR >= 103
    direct_substreams(config, enabled);
#endif
#if OOA_ABI_MINOR >= 109
    direct_slots(config, enabled);
    ajoc_slots(config);
#endif
#if OOA_ABI_MINOR >= 115
    direct_dual_lfe(config, enabled);
#endif
#if OOA_ABI_MINOR >= 119
    wide_objects(config);
#endif
#if OOA_ABI_MINOR >= 125
    layout_trim(config, enabled);
#endif
#if OOA_ABI_MINOR >= 129
    screen_trim(config, enabled);
#endif
    ajoc_modes(config, enabled);
#if OOA_ABI_MINOR >= 133
    main_groups(config);
#endif
    if (!enabled) return 0;
    multichannel(config);
    seven_channels(config);
    direct_objects(config);
#if OOA_ABI_MINOR >= 132
    if (api.abi_minor >= 132) {
        ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_AC4_AJOC_MAIN};
        CHECK(api.query_capability(&query, &info) == OOA_OK);
        const uint32_t main_supported = info.supported;
        query.feature = OOA_CAP_AC4_AJOC_WET;
        CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == main_supported);
        config.required_flags = OOA_AC4_AJOC_MAIN;
        create(config, OOA_INVALID_ARGUMENT);
        config.required_flags |= OOA_AC4_AJOC_BIND_SLOTS;
        ooa_ac4_reader* main_reader = create(config, main_supported ? OOA_OK : OOA_UNSUPPORTED);
        if (main_reader) api.ac4_destroy(main_reader);
        config.required_flags |= OOA_AC4_AJOC_WET;
        create(config, OOA_INVALID_ARGUMENT);
    }
#endif
    config.required_flags = OOA_AC4_ASF_MULTICHANNEL | UINT32_C(0x80000000);
    create(config, OOA_UNSUPPORTED);
    config.required_flags = 0;
    config.input_mode = 2;
    create(config, OOA_INVALID_ARGUMENT);
    config.input_mode = OOA_ACCESS_UNIT;
    config.struct_size = END_FIELD(ooa_ac4_config, input_mode) - 1;
    create(config, OOA_ABI_MISMATCH);
    config.struct_size = END_FIELD(ooa_ac4_config, input_mode);
    ooa_ac4_reader* reader = create(config, OOA_OK);
    float samples[2 * (1602 + 1601)];
    delayed(reader, 1, samples);
    api.ac4_destroy(reader);

    config.struct_size = sizeof(config);
    config.input_mode = OOA_BYTE_STREAM;
    reader = create(config, OOA_OK);
    delayed(reader, 0, samples);
    pcm_overflow(reader, transform);
    pcm_overflow(reader, filter_on_push);
    pcm_overflow(reader, filter_on_finish);
    framing_error(reader, OOA_CORRUPT);
    framing_error(reader, OOA_TRUNCATED);
    immediate(reader);
    api.ac4_destroy(reader);
    return 0;
}
