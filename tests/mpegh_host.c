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

/* MHAS label 5. The middle AU (VARIABLE[0]) contributes only its overlap
   to the last SHORT frame. PCM probes below use fixtures/mpegh_fd.reference. */
static const uint8_t stream[] = {
    0x38, 0x10, 0x07, 0x0b, 0x19, 0x00, 0x80, 0x02, 0x02, 0x00,
    0xe1, 0x58, 0x10, 0x02, 0xa0, 0x60,
    0x58, 0x10, 0x07, 0x88, 0x06, 0x2f, 0x03, 0xa9, 0xa0, 0x60,
    0xe1, 0x58, 0x10, 0x02, 0xa4, 0x00,
    0x58, 0x10, 0x19, 0x88, 0x0c, 0x90, 0x9c, 0x17, 0xd8, 0x5f, 0x2d, 0x16, 0x88, 0xdc,
    0x90, 0x8b, 0x28, 0xc0, 0x00, 0x03, 0xf1, 0xa4, 0x78, 0xf5, 0xbf, 0x37, 0x3e, 0xc0,
    0xe1, 0x58, 0x10, 0x02, 0x81, 0x30,
    0x58, 0x10, 0x07, 0x88, 0x06, 0x2f, 0x03, 0xa9, 0xa0, 0x60
};
static const uint32_t offsets[] = {0, 10, 16, 26, 32, 60, 66, sizeof(stream)};

static ooa_mpegh_reader* create(ooa_mpegh_config config, ooa_status expected) {
    ooa_mpegh_reader* reader = (ooa_mpegh_reader*)1;
    const ooa_status status = api.mpegh_create(&config, &reader);
    if (status != expected) {
        fprintf(stderr, "create(mode=%u, flags=%u) returned %d, expected %d\n",
                config.input_mode, config.required_flags, status, expected);
        exit(1);
    }
    CHECK((reader != NULL) == (expected == OOA_OK));
    return reader;
}

static void push(ooa_mpegh_reader* reader, const uint8_t* data, uint32_t size, ooa_mpegh_block* block,
                 ooa_status expected, uint32_t bytes) {
    uint32_t used = UINT32_MAX;
    ooa_status status = api.mpegh_push(reader, data, size, &used, block);
    if (status != expected || used != bytes) {
        fprintf(stderr, "push(%u) returned %d and consumed %u, expected %d and %u\n",
                size, status, used, expected, bytes);
        exit(1);
    }
}

/* The host and the loaded library can know different block revisions. */
static void check_view(const ooa_mpegh_block* b, size_t capacity) {
    size_t full_size = sizeof(*b);
#if OOA_ABI_MINOR >= 129
    if (api.abi_minor < 129) {
        /* The new mask may occupy tail padding in the previous ABI. */
        const size_t end = END_FIELD(ooa_mpegh_block, uniform_spread_mask);
        const size_t alignment = _Alignof(ooa_mpegh_block);
        full_size = (end + alignment - 1) / alignment * alignment;
    }
#endif
#if OOA_ABI_MINOR >= 118
    if (api.abi_minor < 118) full_size = END_FIELD(ooa_mpegh_block, hoa_normalization);
#endif
#if OOA_ABI_MINOR >= 76
    if (api.abi_minor < 76) full_size = END_FIELD(ooa_mpegh_block, object_spreads);
#endif
#if OOA_ABI_MINOR >= 74
    if (api.abi_minor < 74) full_size = END_FIELD(ooa_mpegh_block, object_updates);
#endif
#if OOA_ABI_MINOR >= 71
    if (api.abi_minor < 71) full_size = END_FIELD(ooa_mpegh_block, speaker_roles);
#endif
    if (api.abi_minor < 70) full_size = END_FIELD(ooa_mpegh_block, trim_end);
    CHECK(b->struct_size == capacity && b->required_size >= full_size);
    CHECK(b->written_size == (capacity < full_size ? capacity : full_size));
    for (size_t i = b->written_size; i < sizeof(*b); ++i) CHECK(((const unsigned char*)b)[i] == 0xa5);
}

static void samples(const ooa_mpegh_block* b, const double expected[3][2]) {
    const uint32_t probes[] = {0, 321, b->frames - 1};
    CHECK(b->pcm && b->sample_rate == 48000 && b->channels == 2);
    for (unsigned i = 0; i < 3; ++i)
        for (unsigned ch = 0; ch < 2; ++ch)
            CHECK(fabs(b->pcm[2 * probes[i] + ch] - expected[i][ch]) < 5e-8);
}

static void packets(ooa_mpegh_reader* reader, uint64_t current, int split) {
    static const double first[][2] = {{0.010971034925, 0}, {0.010789738226, 0}, {-0.088320502665, 0}};
    static const double last[][2] = {
        {0.007228865787, -0.009529363436}, {0.031183253082, 0.024561555018}, {-0.031526340249, 0.000573857419}
    };
    ooa_mpegh_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = sizeof(b);
    for (unsigned i = 0; i + 1 < sizeof(offsets) / sizeof(offsets[0]); ++i) {
        const uint32_t end = offsets[i + 1];
        const int frame = i && !(i % 2);
        uint32_t pos = offsets[i];
        if (split) {
            while (pos + 1 < end) {
                push(reader, stream + pos, 1, &b, OOA_NEED_INPUT, 1);
                ++pos;
            }
        }
        /* The following packet stays with the caller, even on NEED_INPUT. */
        push(reader, stream + pos, sizeof(stream) - pos, &b, frame ? OOA_OK : OOA_NEED_INPUT, end - pos);
        if (!frame) continue;
        check_view(&b, sizeof(b));
#if OOA_ABI_MINOR >= 70
        if (api.abi_minor >= 70) {
            CHECK(b.cicp_layout == 2 && b.channels == 2 && b.speaker_roles);
            CHECK(b.cicp_speakers && b.cicp_speakers[0] == 0 && b.cicp_speakers[1] == 1);
            CHECK(b.speaker_roles[0] == OOA_FRONT_LEFT && b.speaker_roles[1] == OOA_FRONT_RIGHT);
        }
#endif
#if OOA_ABI_MINOR >= 71
        if (api.abi_minor >= 71) CHECK(!b.object_count && !b.object_update_count && !b.object_updates);
#endif
#if OOA_ABI_MINOR >= 76
        if (api.abi_minor >= 76) CHECK(!b.hoa_order && !b.hoa_normalization);
#endif
        CHECK(b.epoch == current && b.label == 5 && b.independent && !b.preroll_count);
        CHECK(b.source_byte_offset == offsets[i] && b.source_bytes == end - offsets[i]);
        CHECK(b.access_unit == i / 2 - 1 && b.start_sample == (i == 2 ? 0 : 928));
        if (i == 2) {
            CHECK(b.trim_start == 96 && !b.trim_end && b.frames == 928);
            samples(&b, first);
        } else if (i == 4) {
            CHECK(b.trim_start == 1024 && !b.trim_end && !b.frames && !b.pcm);
        } else {
            CHECK(!b.trim_start && b.trim_end == 304 && b.frames == 720);
            samples(&b, last);
        }
    }
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    push(reader, stream, sizeof(stream), &b, OOA_INVALID_STATE, 0);
}

static void errors(ooa_mpegh_reader* reader) {
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    const uint8_t sync[] = {0xc0, 0x01, 0xa4};
    CHECK(api.mpegh_reset(reader, epoch + 1) == OOA_OK);
    push(reader, stream, sizeof(stream), &b, OOA_NEED_INPUT, 10);
    push(reader, stream + 16, 10, &b, OOA_OK, 10);
    push(reader, sync, 2, &b, OOA_NEED_INPUT, 2);
    push(reader, sync + 2, 1, &b, OOA_CORRUPT, 0);
    CHECK(api.mpegh_finish(reader, &b) == OOA_CORRUPT);
    push(reader, stream, sizeof(stream), &b, OOA_CORRUPT, 0);
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.status == OOA_CORRUPT && d.message && d.message[0]);
    CHECK(d.stage == OOA_STAGE_FRAMING && d.epoch == epoch + 1 && d.byte_known && d.source_byte_offset == 20);
    CHECK(d.au_known && d.access_unit == 1 && d.sample_known && d.sample == 1024);

    /* Escape both length extensions. Only the header has arrived at EOF. */
    const uint8_t large[] = {0x07, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    CHECK(api.mpegh_reset(reader, epoch + 2) == OOA_OK);
    push(reader, large, 1, &b, OOA_NEED_INPUT, 1);
    push(reader, large + 1, sizeof(large) - 1, &b, OOA_NEED_INPUT, sizeof(large) - 1);
    CHECK(api.mpegh_finish(reader, &b) == OOA_TRUNCATED);
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_FRAMING && !d.source_byte_offset);
    CHECK(api.mpegh_reset(reader, epoch + 3) == OOA_OK);
    push(reader, stream, 10, &b, OOA_NEED_INPUT, 10);
    push(reader, stream + 10, 6, &b, OOA_NEED_INPUT, 6);
    CHECK(api.mpegh_finish(reader, &b) == OOA_TRUNCATED);
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_BASE && d.source_byte_offset == 16);
    CHECK(api.mpegh_reset(reader, epoch + 4) == OOA_OK);
    push(reader, stream + 16, 10, &b, OOA_CORRUPT, 0); /* New epoch requires a config. */
    CHECK(api.mpegh_reset(reader, epoch + 5) == OOA_OK);
    push(reader, stream, 10, &b, OOA_NEED_INPUT, 10);
    const uint8_t dependent[] = {0x58, 0x10, 0x01, 0x00};
    push(reader, dependent, sizeof(dependent), &b, OOA_UNSUPPORTED, 0);
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED);
    CHECK(d.stage == OOA_STAGE_BASE && d.source_byte_offset == 10 && !d.access_unit);
    CHECK(api.mpegh_reset(reader, epoch + 6) == OOA_OK);
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.status == OOA_OK);
}

/* Independent seed then two dependent frames from fixtures/mpegh_history.py.
   The middle AU is fully trimmed but primes both overlap and arithmetic
   contexts. The following left channel resets its arithmetic context. */
static void dependent_history(void) {
    static const uint8_t seed[] = {
        0x58, 0x10, 15, 0x88, 0x0e, 0x28, 0x00, 0x18, 0x2d, 0x19, 0x51,
        0x2d, 0x29, 0x00, 0xb9, 0x35, 0x19, 0x50
    };
    static const uint8_t prior[] = {
        0x58, 0x10, 16, 0x08, 0x0e, 0x29, 0x00, 0xe7, 0x90, 0x71, 0x6e,
        0x9e, 0x02, 0x0a, 0xbb, 0x3f, 0xf6, 0x24, 0x9a
    };
    static const uint8_t target[] = {
        0x58, 0x10, 25, 0x08, 0x20, 0x33, 0x68, 0xa1, 0x00, 0x2c, 0xc7,
        0x0a, 0xd7, 0xff, 0x41, 0xae, 0x9a, 0x0a, 0x2a, 0x52, 0x80, 0x36, 0x66,
        0xca, 0xe6, 0xca, 0x7e, 0xe0
    };
    const double probes[][2] = {
        {-0.007437590704, -0.005765767268}, {0.000224975289, -0.002359807659}, {0.007449320185, -0.014957261675}
    };
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM};
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    float pcm[2048];
    for (unsigned trim = 0; trim <= 1; ++trim) {
        CHECK(api.mpegh_reset(reader, trim) == OOA_OK);
        push(reader, stream, 10, &b, OOA_NEED_INPUT, 10);
        push(reader, seed, sizeof(seed), &b, OOA_OK, sizeof(seed));
        CHECK(b.independent && b.frames == 1024);
        if (trim) push(reader, stream + 26, 6, &b, OOA_NEED_INPUT, 6);
        for (unsigned i = 0; i < sizeof(prior); ++i)
            push(reader, prior + i, 1, &b, i + 1 == sizeof(prior) ? OOA_OK : OOA_NEED_INPUT, 1);
        CHECK(!b.independent && b.frames == (trim ? 0 : 1024) && (b.pcm == NULL) == trim);
        push(reader, target, sizeof(target), &b, OOA_OK, sizeof(target));
        CHECK(!b.independent && b.access_unit == 2 && b.start_sample == (trim ? 1024 : 2048));
        CHECK(b.frames == 1024 && b.epoch == trim);
        samples(&b, probes);
        if (trim) CHECK(!memcmp(pcm, b.pcm, sizeof(pcm)));
        else memcpy(pcm, b.pcm, sizeof(pcm));
        CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    }
    CHECK(api.mpegh_reset(reader, 2) == OOA_OK);
    push(reader, stream, 10, &b, OOA_NEED_INPUT, 10);
    push(reader, prior, sizeof(prior), &b, OOA_UNSUPPORTED, 0);
    api.mpegh_destroy(reader);
}

/* LONG_START, two groups of 2+6 short transforms, LONG_STOP. The
   interleaved probes come from direct cosine summation. */
static void grouped_windows(void) {
    static const uint8_t data[] = {
        0x58, 0x10, 8, 0x8a, 0x06, 0x2e, 0x03, 0xaa, 0xc0, 0x3d, 0xc0,
        0x58, 0x10, 16, 0x0c, 0x1b, 0xf1, 0x48, 0x70, 0x4f, 0x55, 0x45,
        0xd6, 0x9c, 0x36, 0x93, 0x84, 0x3d, 0x54, 0xd8,
        0x58, 0x10, 8, 0x0e, 0x06, 0x2d, 0x01, 0x0d, 0x68, 0x08, 0x00
    };
    static const double expected[][3][2] = {
        {{0.000033870495, -0.000021467796}, {0.008524072579, 0.016578341216}, {-0.044160251332, 0.027989648962}},
        {{-0.044228057328, 0.027690710174}, {-0.059850358661, -0.017998416220}, {0, 0}},
        {{0, 0}, {0.000251467352, -0.000077284891}, {0.055809143137, 0.022080132161}}
    };
    ooa_mpegh_config config = {.struct_size = sizeof(config), .input_mode = OOA_BYTE_STREAM};
    ooa_mpegh_reader* reader = create(config, OOA_OK);
    ooa_mpegh_block block = {.struct_size = sizeof(block)};
    push(reader, stream, 10, &block, OOA_NEED_INPUT, 10);
    unsigned offset = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned bytes = 3 + data[offset + 2];
        push(reader, data + offset, bytes - 1, &block, OOA_NEED_INPUT, bytes - 1);
        push(reader, data + offset + bytes - 1, sizeof(data) - offset - bytes + 1, &block, OOA_OK, 1);
        CHECK(block.source_byte_offset == 10 + offset && block.source_bytes == bytes);
        CHECK(block.access_unit == i && block.start_sample == i * 1024 && block.frames == 1024);
        samples(&block, expected[i]);
        if (i == 1) {
            CHECK(fabs(block.pcm[1200] + 0.001735948641) < 5e-8);
            CHECK(fabs(block.pcm[1201] + 0.001245970641) < 5e-8);
        }
        offset += bytes;
    }
    CHECK(api.mpegh_finish(reader, &block) == OOA_END);
    api.mpegh_destroy(reader);
}

/* fixtures/mpegh_tns.py AU 0 has common TNS, AU 1 switches
   to a KBD tail with individual left and right filters. */
static void tns_windows(void) {
    static const uint8_t common[] = {
        0x98, 0x0e, 0x3f, 0x79, 0x03, 0xc0, 0x80, 0x23, 0xda, 0x00, 0x06, 0x0b,
        0x46, 0x54, 0x4b, 0x4a, 0x40, 0x2e, 0x4d, 0x46, 0x54
    };
    static const uint8_t separate[] = {
        0x1b, 0x16, 0x1d, 0x20, 0x07, 0x87, 0xc2, 0x00, 0x1e, 0x00, 0x20, 0x1e,
        0x00, 0x1e, 0xe9, 0xe7, 0xeb, 0x8f, 0xd6, 0x35, 0x10, 0x05, 0x81, 0x32,
        0x07, 0x68, 0x68, 0x22, 0x5c, 0xc0
    };
    const double first[][2] = {
        {0.000008398909, -0.000001440789}, {0.001838200871, 0.002686048122}, {-0.010950473117, 0.001878496517}
    };
    const double second[][2] = {
        {-0.011057715055, 0.002028312088}, {-0.004522711676, -0.012231174007}, {0.000869630451, -0.007931710234}
    };
    ooa_mpegh_config cfg = {.struct_size = sizeof(cfg), .input_mode = OOA_ACCESS_UNIT,
                            .raw_config = stream + 3, .raw_config_bytes = 7};
    ooa_mpegh_reader* reader = create(cfg, OOA_OK);
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    push(reader, common, sizeof(common), &b, OOA_OK, sizeof(common));
    CHECK(b.independent && b.frames == 1024 && !b.start_sample);
    samples(&b, first);
    push(reader, separate, sizeof(separate), &b, OOA_OK, sizeof(separate));
    CHECK(!b.independent && b.frames == 1024 && b.start_sample == 1024);
    samples(&b, second);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}

static void raw_samples(void) {
    /* AudioPreRoll begins with the same configuration at bit 15 and
       VARIABLE[0] at bit 107. Current L,R are (20,+1,188), (31,+1,184).
       The second AU uses (20,-1,184), (31,+1,180). */
    uint8_t config[] = {0x0b, 0x19, 0x00, 0x80, 0x02, 0x16, 0x60, 0x20, 0x00};
    const uint8_t pre[] = {
        0xc4, 0xb2, 0x16, 0x32, 0x01, 0x00, 0x04, 0x2c, 0xc0, 0x40, 0x00, 0x20, 0x03, 0x30, 0x80, 0xc9,
        0x09, 0xc1, 0x7d, 0x85, 0xf2, 0xd1, 0x68, 0x8d, 0xc9, 0x08, 0xb2, 0x8c, 0x00, 0x00, 0x3f, 0x1a,
        0x47, 0x8f, 0x5b, 0xf3, 0x73, 0xec, 0x02, 0x08, 0x8b, 0xc0, 0x03, 0xf1, 0x75, 0xc0, 0x01, 0xfd, 0x90
    };
    const uint8_t next[] = {0x84, 0x11, 0x17, 0x00, 0x07, 0xe2, 0xcb, 0x40, 0x03, 0xfb, 0x20};
    const double first[][2] = {
        {0.007226752778, -0.009493869241}, {-0.018553540982, 0.037150922823}, {-0.085560074958, -0.046284534582}
    };
    const double second[][2] = {
        {-0.091156490778, -0.041990181775}, {-0.075437953447, -0.043525890433}, {0.042712892738, -0.023170832509}
    };
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_ACCESS_UNIT,
                          .raw_config = config, .raw_config_bytes = sizeof(config)};
    config[0] = 15;
    create(c, OOA_UNSUPPORTED);
    config[0] = 11;
    --c.raw_config_bytes;
    create(c, OOA_CORRUPT);
    ++c.raw_config_bytes;
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    memset(config, 0, sizeof(config));
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    push(reader, NULL, 0, &b, OOA_INVALID_ARGUMENT, 0);
    push(reader, NULL, 1, &b, OOA_INVALID_ARGUMENT, 0);
    b.struct_size = END_FIELD(ooa_mpegh_block, pcm) - 1;
    push(reader, pre, sizeof(pre), &b, OOA_ABI_MISMATCH, 0);
    b.struct_size = sizeof(b);
    push(reader, pre, sizeof(pre), &b, OOA_OK, sizeof(pre));
    CHECK(!b.epoch && !b.label && !b.source_byte_offset && b.source_bytes == sizeof(pre));
    CHECK(!b.access_unit && !b.start_sample && b.frames == 1024 && b.preroll_count == 1);
    samples(&b, first);
    /* The 1.69 view ends at trim_end. */
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_mpegh_block, trim_end);
    push(reader, next, sizeof(next), &b, OOA_OK, sizeof(next));
    check_view(&b, END_FIELD(ooa_mpegh_block, trim_end));
    CHECK(b.access_unit == 1 && b.start_sample == 1024 && b.frames == 1024 && !b.preroll_count);
    CHECK(b.source_byte_offset == sizeof(pre) && b.source_bytes == sizeof(next) && !b.trim_start && !b.trim_end);
    samples(&b, second);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    CHECK(api.mpegh_reset(reader, epoch) == OOA_OK);
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_mpegh_block, pcm);
    push(reader, pre, sizeof(pre), &b, OOA_OK, sizeof(pre));
    check_view(&b, END_FIELD(ooa_mpegh_block, pcm));
    CHECK(b.epoch == epoch && !b.start_sample && !b.access_unit);
    samples(&b, first);
    push(reader, next, sizeof(next) - 1, &b, OOA_CORRUPT, 0);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_BASE && d.source_byte_offset == sizeof(pre));
    api.mpegh_destroy(reader);
}

#if OOA_ABI_MINOR >= 70
/* fixtures/mpegh_bed.py and mpegh_oam.py use the same signed coefficients.
   Scale 180 gives 1/32. AU 1 adds a bin at scale 184 to the preceding tail. */
static void cosine_signal(const ooa_mpegh_block* b, unsigned ch, unsigned k) {
    const double step = acos(-1.0) / 1024;
    const double gain = (k % 2 ? -pow(2.0, 4.0 / 3.0) : 1.0) / 32;
    for (unsigned i = 0; i < b->frames; ++i) {
        const unsigned n = i + b->trim_start;
        const unsigned t = n + (b->access_unit ? 1024 : 0);
        double value = gain * cos(step * (t + 512.5) * (k + 0.5)) * sin(step * (t + 0.5) / 2);
        if (b->access_unit)
            value += (k % 2 ? 1.0 : -1.0) / 16 * cos(step * (n + 512.5) * ((k ^ 1u) + 0.5)) *
                     sin(step * (n + 0.5) / 2);
        CHECK(fabs(b->pcm[i * b->channels + ch] - value) < 5e-8);
    }
}

#if OOA_ABI_MINOR >= 129
static void separate_beds(unsigned enabled) {
    /* MHAS packets from fixtures/mpegh_bed.py separate_groups(103).
       Two L/R pairs carry different cosines at the same CICP positions. */
    static const uint8_t cfg[] = {0x28, 0x0a, 0x0c, 0x19, 0x00, 0x82, 0x02, 0x01, 0x09, 0x00, 0x40, 0x00};
    static const uint8_t first[] = {
        0x48, 0x13, 0x88, 0x12, 0x2d, 0x00, 0xd9, 0xd6, 0x80, 0x5d, 0x9c,
        0x08, 0x12, 0x2d, 0x00, 0xf3, 0xab, 0x40, 0x3c, 0x2c, 0x00
    };
    static const uint8_t next[] = {
        0x48, 0x11, 0x08, 0x12, 0x2e, 0x00, 0x56, 0x5c, 0x00, 0xd2,
        0x10, 0x24, 0x5c, 0x00, 0xc6, 0x5c, 0x00, 0xdd, 0x00
    };
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM};
    c.required_flags = OOA_MPEGH_FD_BED_GROUPS | OOA_MPEGH_FD_HOA;
    create(c, OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_BED_GROUPS | OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_DOWNMIX;
    c.downmix_layout = 2;
    create(c, OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_BED_GROUPS | OOA_MPEGH_FD_BED;
    if (!enabled || api.abi_minor < 129) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    const uint32_t minimum = END_FIELD(ooa_mpegh_block, bed_group_start_mask);
    ooa_mpegh_block b = {.struct_size = minimum - 1};
    push(reader, cfg, sizeof(cfg), &b, OOA_ABI_MISMATCH, 0);
    CHECK(api.mpegh_finish(reader, &b) == OOA_ABI_MISMATCH);
    b.struct_size = minimum;
    push(reader, cfg, sizeof(cfg), &b, OOA_NEED_INPUT, sizeof(cfg));
    for (unsigned au = 0; au < 2; ++au) {
        const uint8_t* data = au ? next : first;
        const uint32_t size = au ? sizeof(next) : sizeof(first);
        b.struct_size = END_FIELD(ooa_mpegh_block, uniform_spread_mask);
        push(reader, data, size, &b, OOA_ABI_MISMATCH, 0);
        b.struct_size = minimum;
        push(reader, data, size, &b, OOA_OK, size);
        CHECK(b.access_unit == au && b.frames == 1024 && b.channels == 4 && !b.cicp_layout);
        CHECK(b.written_size == minimum && b.bed_group_start_mask == 5);
        for (unsigned ch = 0; ch < 4; ++ch) {
            CHECK(b.cicp_speakers[ch] == ch % 2);
            CHECK(b.speaker_roles[ch] == (ch % 2 ? OOA_FRONT_RIGHT : OOA_FRONT_LEFT));
            cosine_signal(&b, ch, ch < 2 ? ch + 4 : ch + 8);
        }
    }
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    /* A fresh stereo programme retains the option, with one group. */
    CHECK(api.mpegh_reset(reader, epoch) == OOA_OK);
    push(reader, stream, offsets[1], &b, OOA_NEED_INPUT, offsets[1]);
    push(reader, stream + offsets[2], offsets[3] - offsets[2], &b, OOA_OK, offsets[3] - offsets[2]);
    CHECK(b.epoch == epoch && !b.access_unit && b.cicp_layout == 2 && b.bed_group_start_mask == 1);
    api.mpegh_destroy(reader);

    c.required_flags = OOA_MPEGH_FD_BED;
    reader = create(c, OOA_OK);
    push(reader, cfg, sizeof(cfg), &b, OOA_UNSUPPORTED, 0);
    api.mpegh_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 108
static void bed_matrix(unsigned enabled, const uint8_t* au, uint32_t size) {
    /* fixtures/mpegh_downmix.py: the coded stereo matrix takes only Ls and Rs. */
    static const uint8_t config[] = {
        0x0c, 0x19, 0x01, 0x80, 0x0a, 0x32, 0x00, 0x04, 0x80, 0x41,
        0x9a, 0x08, 0x94, 0x20, 0x03, 0x60, 0x3f, 0x08, 0x18, 0x00
    };
    const uint32_t flags = OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_DOWNMIX;
    ooa_mpegh_config c = {.struct_size = sizeof(c), .required_flags = flags, .input_mode = OOA_ACCESS_UNIT,
                          .raw_config = config, .raw_config_bytes = sizeof(config), .downmix_layout = 2};
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_MPEGH_FD_BED_DOWNMIX};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    if (api.abi_minor < 108) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
#if OOA_ABI_MINOR >= 130
    q.required_flags = OOA_MPEGH_FD_MAE;
    if (api.abi_minor >= 130)
        CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    else
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
#endif
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    c.struct_size = END_FIELD(ooa_mpegh_config, downmix_layout) - 1;
    create(c, OOA_ABI_MISMATCH);
    c.struct_size = sizeof(c);
    c.required_flags |= OOA_MPEGH_FD_MAE;
    create(c, OOA_UNSUPPORTED); /* Raw configuration lacks a scene. */
    c.required_flags = flags | OOA_MPEGH_FD_MAE_DOWNMIX;
    create(c, OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_BED_DOWNMIX;
    create(c, OOA_UNSUPPORTED);
    c.required_flags = flags;
    c.downmix_layout = 0;
    create(c, OOA_INVALID_ARGUMENT);
    c.downmix_layout = 64;
    create(c, OOA_INVALID_ARGUMENT);
    c.downmix_layout = 1;
    create(c, OOA_UNSUPPORTED);
    c.downmix_layout = 2;
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block block = {.struct_size = sizeof(block)};
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass) CHECK(api.mpegh_reset(reader, pass) == OOA_OK);
        push(reader, au, size, &block, OOA_OK, size);
        CHECK(block.epoch == pass && block.start_sample == 0 && block.frames == 1024);
        CHECK(block.cicp_layout == 2 && block.channels == 2 && block.pcm);
        CHECK(block.speaker_roles[0] == OOA_FRONT_LEFT && block.speaker_roles[1] == OOA_FRONT_RIGHT);
        CHECK(block.cicp_speakers[0] == 0 && block.cicp_speakers[1] == 1);
        cosine_signal(&block, 0, 8);
        cosine_signal(&block, 1, 9);
        CHECK(api.mpegh_finish(reader, &block) == OOA_END);
    }
    api.mpegh_destroy(reader);
#if OOA_ABI_MINOR >= 130
    /* Same Ls/Rs matrix, MAE preset 7 mutes source slots 4 and 5. */
    static const uint8_t interactive[] = {
        0x0c, 0x19, 0x01, 0x80, 0x0a, 0x32, 0x00, 0x04, 0x80, 0x51, 0x9a, 0x08,
        0x94, 0x20, 0x03, 0x60, 0x3f, 0x08, 0x18, 0x03, 0xf0, 0x3c, 0x34, 0x13,
        0x0d, 0xd5, 0x00, 0xe0, 0x26, 0xee, 0xa8, 0x02, 0x08, 0x14, 0x01, 0x38,
        0x02, 0x68, 0x02, 0x80
    };
    c.required_flags |= OOA_MPEGH_FD_MAE;
    c.raw_config = interactive;
    c.raw_config_bytes = sizeof(interactive);
    if (api.abi_minor < 130) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    reader = create(c, OOA_OK);
    ooa_mpegh_interaction view = {.struct_size = END_FIELD(ooa_mpegh_interaction, downmix_id) - 1};
    CHECK(api.mpegh_interaction(reader, &view) == OOA_ABI_MISMATCH);
    view.struct_size++;
    CHECK(api.mpegh_interaction(reader, &view) == OOA_OK && view.downmix_id == 9 && view.group_count == 2);
    CHECK(view.groups[1].signal_mask == 0x30 && !view.groups[1].on);
    push(reader, au, size, &block, OOA_OK, size);
    CHECK(block.channels == 2 && block.frames == 1024);
    for (unsigned i = 0; i < block.frames * block.channels; ++i) CHECK(block.pcm[i] == 0);
    CHECK(api.mpegh_reset(reader, 2) == OOA_OK);
    ooa_mpegh_selection defaults = {.struct_size = sizeof(defaults), .preset_id = OOA_MPEGH_NONE};
    CHECK(api.mpegh_select(reader, &defaults) == OOA_OK);
    push(reader, au, size, &block, OOA_OK, size);
    cosine_signal(&block, 0, 8);
    cosine_signal(&block, 1, 9);
    api.mpegh_destroy(reader);
#endif
}
#endif

#if OOA_ABI_MINOR >= 120
static void bed_equalizer(unsigned enabled) {
    /* fixtures/mpegh_bed.py and mpegh_downmix.py. Route Ls and Rs to stereo.
       Only Ls has a 200 Hz peak (Q=1, +6 dB). Both configurations signal
       AudioPreRoll. The first independent AU embeds one hidden input AU. */
    static const uint8_t flat[] = {
        0x0c, 0x19, 0x01, 0x80, 0x0a, 0x46, 0x60, 0x20, 0x00, 0x48, 0x04, 0x19,
        0xa0, 0x89, 0x42, 0x00, 0x36, 0x03, 0xf0, 0x81, 0x80
    };
    static const uint8_t config[] = {
        0x38, 0x10, 0x19, 0x0c, 0x19, 0x01, 0x80, 0x0a, 0x46, 0x60, 0x20, 0x00,
        0x48, 0x04, 0x1d, 0xa0, 0x89, 0x42, 0x00, 0x83, 0x08, 0x4a, 0x9f, 0x20,
        0x08, 0x0f, 0xc2, 0x06
    };
    static const uint8_t first[] = {
        0x58, 0x10, 0x3b, 0xc3, 0xc0, 0x20, 0x03, 0x70, 0x81, 0x22, 0xd0, 0x0d,
        0x9d, 0x68, 0x05, 0xd9, 0xc1, 0x68, 0x04, 0x03, 0xae, 0xb4, 0x00, 0x84,
        0x60, 0x40, 0x91, 0x68, 0x07, 0x83, 0x5a, 0x01, 0xd8, 0xf6, 0x02, 0x04,
        0x8b, 0x40, 0x36, 0x75, 0xa0, 0x17, 0x67, 0x05, 0xa0, 0x10, 0x0e, 0xba,
        0xd0, 0x02, 0x11, 0x81, 0x02, 0x45, 0xa0, 0x1e, 0x0d, 0x68, 0x07, 0x63,
        0xd8, 0x00
    };
    static const uint8_t second[] = {
        0x58, 0x10, 0x18, 0x04, 0x09, 0x17, 0x00, 0x2b, 0x2e, 0x00, 0x69, 0x17,
        0x00, 0x40, 0x17, 0x97, 0x00, 0x10, 0xd8, 0x40, 0x91, 0x70, 0x03, 0x11,
        0x70, 0x03, 0x74
    };
    const uint32_t matrix = OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_DOWNMIX;
    const uint32_t flags = matrix | OOA_MPEGH_FD_DOWNMIX_EQ;
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_ACCESS_UNIT, .epoch = epoch,
                          .raw_config = config + 3, .raw_config_bytes = sizeof(config) - 3,
                          .required_flags = flags, .downmix_layout = 2};
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_MPEGH_FD_BED_DOWNMIX,
                              .required_flags = OOA_MPEGH_FD_DOWNMIX_EQ};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    if (api.abi_minor < 120) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    q.feature = OOA_CAP_MPEGH_FD_BED;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    q.feature = OOA_CAP_MPEGH_FD_BED_DOWNMIX;
    q.required_flags = flags;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    c.struct_size = END_FIELD(ooa_mpegh_config, downmix_layout) - 1;
    create(c, OOA_ABI_MISMATCH);
    c.struct_size = sizeof(c);
    const uint32_t invalid[] = {matrix, flags ^ OOA_MPEGH_FD_BED, flags ^ OOA_MPEGH_FD_BED_DOWNMIX,
                                flags | OOA_MPEGH_FD_MAE, flags | OOA_MPEGH_FD_BED_22_2};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        c.required_flags = invalid[i];
        create(c, OOA_UNSUPPORTED);
    }

    /* With the same opt-in, a flat matrix must still emit immediately. */
    c.required_flags = flags;
    c.raw_config = flat;
    c.raw_config_bytes = sizeof(flat);
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    float reference[2][2048], filtered[2][2048];
    for (unsigned i = 0; i < 2; ++i) {
        const uint8_t* data = i ? second : first;
        const uint32_t bytes = (i ? sizeof(second) : sizeof(first)) - 3;
        push(reader, data + 3, bytes, &b, OOA_OK, bytes);
        CHECK(b.channels == 2 && b.frames == 1024 && b.access_unit == i);
        memcpy(reference[i], b.pcm, sizeof(reference[i]));
    }
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);

    c.raw_config = config + 3;
    c.raw_config_bytes = sizeof(config) - 3;
    reader = create(c, OOA_OK);
    push(reader, first + 3, sizeof(first) - 3, &b, OOA_NEED_INPUT, sizeof(first) - 3);
    CHECK(api.mpegh_reset(reader, epoch + 1) == OOA_OK);
    push(reader, first + 3, sizeof(first) - 3, &b, OOA_NEED_INPUT, sizeof(first) - 3);
    push(reader, second + 3, sizeof(second) - 3, &b, OOA_OK, sizeof(second) - 3);
    for (unsigned i = 0; i < 2; ++i) {
        if (i) CHECK(api.mpegh_finish(reader, &b) == OOA_OK);
        CHECK(b.epoch == epoch + 1 && b.access_unit == i && !b.label && b.start_sample == 1024 * i);
        CHECK(b.source_byte_offset == (i ? sizeof(first) - 3 : 0));
        CHECK(b.source_bytes == (i ? sizeof(second) : sizeof(first)) - 3);
        CHECK(b.independent == !i && b.preroll_count == !i && !b.trim_start && !b.trim_end);
        CHECK(b.frames == 1024 && b.channels == 2 && b.cicp_layout == 2 && b.pcm);
        CHECK(b.speaker_roles[0] == OOA_FRONT_LEFT && b.speaker_roles[1] == OOA_FRONT_RIGHT);
        CHECK(b.cicp_speakers[0] == 0 && b.cicp_speakers[1] == 1);
        double change = 0;
        for (unsigned n = 0; n < b.frames; ++n) {
            CHECK(isfinite(b.pcm[2 * n]));
            change = fmax(change, fabs(b.pcm[2 * n] - reference[i][2 * n]));
            CHECK(fabs(b.pcm[2 * n + 1] - reference[i][2 * n + 1]) < 1e-6);
        }
        CHECK(change > 0.001);
        memcpy(filtered[i], b.pcm, sizeof(filtered[i]));
    }
    push(reader, first + 3, sizeof(first) - 3, &b, OOA_INVALID_STATE, 0);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);

    /* Label 5. Truncation packets and split headers consume bytes, not AUs.
       A fully discarded first AU still primes the next block and owns an
       observable zero-length result. Check EOF before releasing any tail. */
    c.input_mode = OOA_BYTE_STREAM;
    c.raw_config = NULL;
    c.raw_config_bytes = 0;
    reader = create(c, OOA_OK);
    for (unsigned pass = 0; pass < 4; ++pass) {
        const unsigned trim = pass == 1 ? 1024 : 96;
        const unsigned first_offset = sizeof(config) + 6, second_offset = first_offset + sizeof(first) + 6;
        CHECK(api.mpegh_reset(reader, epoch + pass) == OOA_OK);
        push(reader, config, sizeof(config), &b, OOA_NEED_INPUT, sizeof(config));
        push(reader, stream + (trim == 1024 ? 26 : 10), 6, &b, OOA_NEED_INPUT, 6);
        push(reader, first, 1, &b, OOA_NEED_INPUT, 1);
        push(reader, first + 1, sizeof(first) - 1, &b, OOA_NEED_INPUT, sizeof(first) - 1);
        push(reader, stream + 60, 6, &b, OOA_NEED_INPUT, 6);
        if (pass >= 2) {
            if (pass == 3) push(reader, second, 2, &b, OOA_NEED_INPUT, 2);
            CHECK(api.mpegh_finish(reader, &b) == OOA_TRUNCATED);
            CHECK(api.mpegh_finish(reader, &b) == OOA_TRUNCATED);
            ooa_diagnostic d = {.struct_size = sizeof(d)};
            CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.status == OOA_TRUNCATED);
            CHECK(d.epoch == epoch + pass && d.stage == (pass == 3 ? OOA_STAGE_FRAMING : OOA_STAGE_BASE));
            CHECK(d.byte_known && d.source_byte_offset == second_offset && d.au_known && d.access_unit == 1);
            CHECK(d.sample_known && d.sample == 1024 - trim);
            continue;
        }
        push(reader, second, 2, &b, OOA_NEED_INPUT, 2);
        b.struct_size = END_FIELD(ooa_mpegh_block, speaker_roles) - 1;
        push(reader, second + 2, sizeof(second) - 2, &b, OOA_ABI_MISMATCH, 0);
        ++b.struct_size;
        push(reader, second + 2, sizeof(second) - 2, &b, OOA_OK, sizeof(second) - 2);
        CHECK(b.epoch == epoch + pass && !b.access_unit && b.label == 5 && !b.start_sample);
        CHECK(b.source_byte_offset == first_offset && b.source_bytes == sizeof(first));
        CHECK(b.independent && b.preroll_count == 1 && b.trim_start == trim && !b.trim_end);
        CHECK(b.frames == 1024 - trim && (b.pcm != NULL) == (b.frames != 0));
        if (b.frames) CHECK(!memcmp(b.pcm, filtered[0] + 2 * trim, 2 * b.frames * sizeof(float)));
        --b.struct_size;
        CHECK(api.mpegh_finish(reader, &b) == OOA_ABI_MISMATCH);
        ++b.struct_size;
        CHECK(api.mpegh_finish(reader, &b) == OOA_OK);
        CHECK(b.epoch == epoch + pass && b.access_unit == 1 && b.label == 5 && b.start_sample == 1024 - trim);
        CHECK(b.source_byte_offset == second_offset && b.source_bytes == sizeof(second));
        CHECK(!b.independent && !b.preroll_count && !b.trim_start && b.trim_end == 304 && b.frames == 720);
        CHECK(b.pcm && !memcmp(b.pcm, filtered[1], 2 * b.frames * sizeof(float)));
        CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    }
    api.mpegh_destroy(reader);
#if OOA_ABI_MINOR >= 124
    /* Same coded AUs. An active 5.1 fold adds centre and the matching
       surround at -3 dB. Probes at 0, 321 and 1023 from direct cosine
       synthesis and a 512-point DFT, including the embedded pre-roll. */
    if (api.abi_minor >= 124) {
        static const uint8_t active[] = {
            0x0c, 0x19, 0x01, 0x80, 0x0a, 0x46, 0x60, 0x20, 0x00, 0x48, 0x04,
            0x1a, 0x80, 0x11, 0x28, 0x40, 0x08, 0xc0, 0x7e, 0x1a, 0x83, 0x78
        };
        static const double expected[][3][2] = {
            {{-.024430732200, -.071130884852}, {.026801341785, -.039693049592}, {-.022363722265, -.077795010168}},
            {{-.022721865312, -.075386478207}, {.001342436195, -.040031208723}, {-.046938317333, -.042398344953}},
            {{-.045897672069, -.044383048743}, {-.049990387151, .001137731442}, {-.022074989181, -.079482015375}},
            {{-.022411659823, -.077060560195}, {-.000528870451, -.041244730453}, {-.045951662794, -.042826921839}}
        };
        c.input_mode = OOA_ACCESS_UNIT;
        c.raw_config = active;
        c.raw_config_bytes = sizeof(active);
        c.required_flags = matrix | OOA_MPEGH_FD_ACTIVE_DOWNMIX;
        reader = create(c, OOA_OK);
        b.struct_size = sizeof(b);
        for (unsigned i = 0; i < 4; ++i) {
            const uint8_t* data = (i & 1) ? second : first;
            const uint32_t bytes = ((i & 1) ? sizeof(second) : sizeof(first)) - 3;
            push(reader, data + 3, bytes, &b, i ? OOA_OK : OOA_NEED_INPUT, bytes);
            if (i) {
                CHECK(b.frames == 1024 && b.access_unit == i - 1 && b.start_sample == 1024 * (i - 1));
                samples(&b, expected[i - 1]);
            }
        }
        CHECK(api.mpegh_finish(reader, &b) == OOA_OK);
        CHECK(b.frames == 1024 && b.access_unit == 3 && b.start_sample == 3072);
        samples(&b, expected[3]);
        CHECK(api.mpegh_finish(reader, &b) == OOA_END);
        api.mpegh_destroy(reader);
    }
#endif
}
#endif

#if OOA_ABI_MINOR >= 111
static void bed_22_2(unsigned enabled) {
    /* fixtures/mpegh_explicit.py: CICP 13 at LC Level 4, au(CICP_13, 0).
       Each slot has one signed coefficient in bin 1 at scale 164 + slot. */
    static const uint8_t config[24] = {0x0e, 0x19, 0x03, 0x40, 0x2e, 0xf0, 0x80, 0, 1, 0, 0, 0, 1};
    static const uint8_t au[] = {
        0x94, 0x80, 0x10, 0x8c, 0x14, 0xa0, 0x10, 0x8c, 0x14, 0xc0, 0x10, 0x8c,
        0x53, 0x80, 0x42, 0x30, 0x54, 0x00, 0x42, 0x30, 0x54, 0x80, 0x42, 0x30,
        0x55, 0x00, 0x42, 0x30, 0x55, 0x80, 0x42, 0x30, 0x56, 0x00, 0x42, 0x31,
        0x5a, 0x01, 0x08, 0xc1, 0x5c, 0x01, 0x08, 0xc1, 0x5e, 0x01, 0x08, 0xc1,
        0x60, 0x01, 0x08, 0xc1, 0x62, 0x01, 0x08, 0xc1, 0x64, 0x01, 0x08, 0xc1,
        0x66, 0x01, 0x08, 0xc1, 0x68, 0x01, 0x08, 0xc1, 0x6a, 0x01, 0x08, 0xc1,
        0x6c, 0x01, 0x08, 0xc1, 0x6e, 0x01, 0x08, 0xc1, 0x70, 0x01, 0x08, 0xc1,
        0x72, 0x01, 0x08, 0xc1, 0x74, 0x01, 0x08, 0xc1, 0x76, 0x01, 0x08, 0xc0
    };
    /* ISO/IEC 23008-3, table 184. LFE2 and LFE3 share the directions
       of the lower front pair but occupy different PCM columns. */
    static const struct { uint32_t index, role; } speakers[] = {
        {15, OOA_WIDE_LEFT}, {16, OOA_WIDE_RIGHT}, {2, OOA_CENTRE}, {26, OOA_LFE},
        {8, OOA_REAR_LEFT}, {9, OOA_REAR_RIGHT}, {0, OOA_FRONT_LEFT}, {1, OOA_FRONT_RIGHT},
        {10, OOA_BACK_CENTRE}, {36, OOA_LFE2}, {13, OOA_SIDE_LEFT}, {14, OOA_SIDE_RIGHT},
        {32, OOA_TOP_FRONT_LEFT}, {33, OOA_TOP_FRONT_RIGHT}, {19, OOA_TOP_FRONT_CENTRE}, {25, OOA_TOP_CENTRE},
        {20, OOA_TOP_REAR_LEFT}, {21, OOA_TOP_REAR_RIGHT}, {23, OOA_TOP_SIDE_LEFT}, {24, OOA_TOP_SIDE_RIGHT},
        {22, OOA_TOP_REAR_CENTRE}, {29, OOA_BOTTOM_FRONT_CENTRE}, {27, OOA_BOTTOM_FRONT_LEFT}, {28, OOA_BOTTOM_FRONT_RIGHT}
    };
    const uint32_t flags = OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_22_2;
    ooa_mpegh_config c = {.struct_size = sizeof(c), .required_flags = OOA_MPEGH_FD_BED,
                          .input_mode = OOA_ACCESS_UNIT, .epoch = epoch,
                          .raw_config = config, .raw_config_bytes = sizeof(config)};
    create(c, OOA_UNSUPPORTED);
    c.required_flags = flags;
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_MPEGH_FD_BED,
                              .required_flags = OOA_MPEGH_FD_BED_22_2};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    if (api.abi_minor < 111) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    q.required_flags = flags;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    /* Test flag combinations before supplying any audio configuration. */
    ooa_mpegh_config other = {.struct_size = sizeof(other), .input_mode = OOA_BYTE_STREAM,
                              .required_flags = OOA_MPEGH_FD_BED_22_2};
    create(other, OOA_UNSUPPORTED);
    const uint32_t conflicts[] = {OOA_MPEGH_FD_MAE, OOA_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_HOA};
    for (size_t i = 0; i < sizeof(conflicts) / sizeof(conflicts[0]); ++i) {
        other.required_flags = flags | conflicts[i];
        create(other, OOA_UNSUPPORTED);
    }
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    push(reader, au, sizeof(au), &b, OOA_OK, sizeof(au));
    CHECK(b.epoch == epoch && b.independent && !b.access_unit && !b.start_sample && b.frames == 1024);
    CHECK(!b.source_byte_offset && b.source_bytes == sizeof(au) && b.sample_rate == 48000);
    CHECK(b.cicp_layout == 13 && b.channels == 24 && !b.object_count && b.pcm && b.cicp_speakers && b.speaker_roles);
    const double step = acos(-1.0) / 1024;
    for (unsigned ch = 0; ch < b.channels; ++ch) {
        CHECK(b.cicp_speakers[ch] == speakers[ch].index && b.speaker_roles[ch] == speakers[ch].role);
        const double gain = -pow(2.0, 4.0 / 3.0) * exp2(ch / 4.0) / 512;
        for (unsigned i = 0; i < b.frames; ++i) {
            const double value = gain * cos(step * (i + 512.5) * 1.5) * sin(step * (i + 0.5) / 2);
            CHECK(fabs(b.pcm[b.channels * i + ch] - value) < 1e-7);
        }
    }
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}
#endif

static void bed(unsigned enabled) {
    /* fixtures/mpegh_bed.py config(6), frames(6)[0]. */
    static const uint8_t config[] = {0x0c, 0x19, 0x01, 0x80, 0x0a, 0x32, 0x00, 0x04, 0x80, 0x00};
    static const uint8_t au[] = {
        0x88, 0x12, 0x2d, 0x00, 0xd9, 0xd6, 0x80, 0x5d, 0x9c, 0x16, 0x80, 0x40, 0x3a, 0xeb,
        0x40, 0x08, 0x46, 0x04, 0x09, 0x16, 0x80, 0x78, 0x35, 0xa0, 0x1d, 0x8f, 0x60
    };
    static const struct { uint32_t role, bin; } channels[] = {
        {OOA_FRONT_LEFT, 4}, {OOA_FRONT_RIGHT, 5}, {OOA_CENTRE, 6},
        {OOA_LFE, 1}, {OOA_SURROUND_LEFT, 8}, {OOA_SURROUND_RIGHT, 9}
    };
#if OOA_ABI_MINOR >= 108
    bed_matrix(enabled, au, sizeof(au));
#endif
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_MPEGH_FD_BED};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.required_flags = OOA_MPEGH_FD_BED;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);

    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_ACCESS_UNIT, .epoch = epoch,
                          .raw_config = config, .raw_config_bytes = sizeof(config)};
    create(c, OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_BED;
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_mpegh_block, speaker_roles) - 1;
    push(reader, au, sizeof(au), &b, OOA_ABI_MISMATCH, 0);
    CHECK(api.mpegh_finish(reader, &b) == OOA_ABI_MISMATCH);
    CHECK(((const unsigned char*)&b)[END_FIELD(ooa_mpegh_block, speaker_roles) - 1] == 0xa5);
    b.struct_size = END_FIELD(ooa_mpegh_block, speaker_roles);
    push(reader, au, sizeof(au), &b, OOA_OK, sizeof(au));
    check_view(&b, END_FIELD(ooa_mpegh_block, speaker_roles));
    CHECK(b.epoch == epoch && !b.access_unit && !b.source_byte_offset && b.source_bytes == sizeof(au));
    CHECK(b.independent && !b.start_sample && b.frames == 1024 && b.sample_rate == 48000);
    CHECK(b.cicp_layout == 6 && b.channels == 6 && b.speaker_roles && b.pcm);
    for (unsigned ch = 0; ch < b.channels; ++ch) {
        CHECK(b.cicp_speakers && b.cicp_speakers[ch] == ch);
        CHECK(b.speaker_roles[ch] == channels[ch].role);
        cosine_signal(&b, ch, channels[ch].bin);
    }
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 71
static void point(ooa_mpegh_object_point actual, ooa_mpegh_object_point expected) {
    CHECK(actual.azimuth == expected.azimuth && actual.elevation == expected.elevation);
    CHECK(actual.radius == expected.radius && fabs(actual.gain - expected.gain) < 1e-12);
}

/* fixtures/mpegh_oam.py: two targets per AU, initially held at START.
   The independent AU ends at MIDDLE. The next uses a delta then an absolute update. */
static void object_block(const ooa_mpegh_block* b, unsigned bed_count, unsigned au, unsigned trim) {
    const double minus6 = pow(10, -6.0 / 20), minus8 = pow(10, -8.0 / 20);
    const ooa_mpegh_object_point targets[][2] = {
        {{30, 30, 1, 1}, {-30, -30, 1, minus6}},
        {{15, 0, 1, minus6}, {-15, 0, 1, 1}},
        {{7.5, 9, 1, minus8}, {-15, 0, 1, 1}},
        {{7.5, 9, 1, minus8}, {-60, 45, 1, 0.1}}
    };
    check_view(b, END_FIELD(ooa_mpegh_block, object_updates));
    CHECK(b->access_unit == au && b->independent == !au && b->sample_rate == 48000);
    CHECK(b->trim_start == trim && !b->trim_end && b->frames == 1024 - trim);
    CHECK((b->pcm != NULL) == (b->frames != 0));
    CHECK(b->channels == bed_count + 2 && b->object_count == 2);
    if (bed_count) {
        CHECK(b->cicp_layout == 2 && b->cicp_speakers && b->speaker_roles);
        CHECK(b->cicp_speakers[0] == 0 && b->cicp_speakers[1] == 1);
        CHECK(b->speaker_roles[0] == OOA_FRONT_LEFT && b->speaker_roles[1] == OOA_FRONT_RIGHT);
    } else {
        CHECK(!b->cicp_layout && !b->cicp_speakers && !b->speaker_roles);
    }
    CHECK(b->object_update_count == 4 && b->object_updates);
    for (unsigned i = 0; i < 4; ++i) {
        const ooa_mpegh_object_update* u = &b->object_updates[i];
        const unsigned slot = i / 2, object = i % 2, row = au * 2 + slot;
        CHECK(u->signal_index == bed_count + object);
        CHECK(u->begin_sample == 512 * slot && u->end_sample == 512 * (slot + 1));
        point(u->first, targets[row ? row - 1 : 0][object]);
        point(u->last, targets[row][object]);
    }
    for (unsigned ch = 0; ch < b->channels; ++ch)
        cosine_signal(b, ch, 6 - bed_count + ch);
}

/* config(bed=True), frames(bed=True): stereo CPE, then two object SCEs. */
static const uint8_t mixed_config[] = {0x0c, 0x19, 0x00, 0x82, 0x02, 0x21, 0x32, 0x01, 0xa9, 0x10, 0xe4, 0x00, 0x00};
static const uint8_t mixed_first[] = {
    0x88, 0x12, 0x2d, 0x00, 0xd9, 0xd6, 0x80, 0x5d, 0x9c, 0x42, 0x18, 0x29, 0xd8, 0x15, 0xb2,
    0x62, 0x02, 0x90, 0x18, 0x15, 0xec, 0x80, 0x98, 0x51, 0x04, 0x00, 0x05, 0xa0, 0x10, 0x0e,
    0xb8, 0xb4, 0x02, 0x01, 0xb7, 0xf8
};
static const uint8_t mixed_next[] = {
    0x08, 0x12, 0x2e, 0x00, 0x56, 0x5c, 0x00, 0xd2, 0x81, 0xe5, 0x6e, 0x6e, 0x2b, 0xb0, 0x79,
    0xf8, 0x0b, 0x80, 0x20, 0x0b, 0xc2, 0xe0, 0x08, 0x03, 0x6c
};

static void object_packets(void) {
    /* MHAS label 5, config() and frames() with no loudspeaker group. */
    static const uint8_t config[] = {
        0x38, 0x10, 11, 0x0c, 0x19, 0x00, 0x80, 0x42, 0x4d, 0x48, 0x87, 0x20, 0x00, 0x00
    };
    static const uint8_t first[] = {
        0x58, 0x10, 27, 0xc2, 0x18, 0x29, 0xd8, 0x15, 0xb2, 0x62, 0x02, 0x90, 0x18, 0x15, 0xec,
        0x80, 0x98, 0x51, 0x04, 0x00, 0x05, 0xa0, 0x10, 0x0e, 0xb8, 0xb4, 0x02, 0x01, 0xb7, 0xf8
    };
    static const uint8_t next[] = {
        0x58, 0x10, 17, 0x40, 0xf2, 0xb7, 0x37, 0x15, 0xd8, 0x3c, 0xfc, 0x05, 0xc0, 0x10, 0x05,
        0xe1, 0x70, 0x04, 0x01, 0xb6
    };
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM,
                          .required_flags = OOA_MPEGH_FD_OBJECTS};
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_mpegh_block, object_updates);
    /* Switching to an object-only stream must clear both borrowed speaker pointers. */
    const uint8_t config_header[] = {0x38, 0x10, sizeof(mixed_config)};
    const uint8_t frame_header[] = {0x58, 0x10, sizeof(mixed_first)};
    push(reader, config_header, sizeof(config_header), &b, OOA_NEED_INPUT, sizeof(config_header));
    push(reader, mixed_config, sizeof(mixed_config), &b, OOA_NEED_INPUT, sizeof(mixed_config));
    push(reader, frame_header, sizeof(frame_header), &b, OOA_NEED_INPUT, sizeof(frame_header));
    push(reader, mixed_first, sizeof(mixed_first), &b, OOA_OK, sizeof(mixed_first));
    object_block(&b, 2, 0, 0);
    CHECK(api.mpegh_reset(reader, epoch) == OOA_OK);
    push(reader, config, sizeof(config), &b, OOA_NEED_INPUT, sizeof(config));
    push(reader, stream + 26, 6, &b, OOA_NEED_INPUT, 6);
    push(reader, first, sizeof(first), &b, OOA_OK, sizeof(first));
    object_block(&b, 0, 0, 1024);
    push(reader, stream + 10, 6, &b, OOA_NEED_INPUT, 6);
    push(reader, next, sizeof(next), &b, OOA_OK, sizeof(next));
    CHECK(b.epoch == epoch && !b.start_sample && b.label == 5 && b.source_bytes == sizeof(next));
    CHECK(b.source_byte_offset == sizeof(config) + sizeof(first) + 12);
    object_block(&b, 0, 1, 96);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}

static void objects(unsigned enabled) {
    uint8_t config[sizeof(mixed_config)];
    memcpy(config, mixed_config, sizeof(config));
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_MPEGH_FD_OBJECTS};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_ACCESS_UNIT, .epoch = epoch,
                          .raw_config = config, .raw_config_bytes = sizeof(config)};
    if (api.abi_minor < 71) {
        CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
        c.required_flags = OOA_MPEGH_FD_OBJECTS;
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
#if OOA_ABI_MINOR >= 112
    query.required_flags = OOA_MPEGH_FD_OAM_REUSE;
    if (api.abi_minor >= 112) {
        CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    } else {
        CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
    }
#endif
    query.required_flags = OOA_MPEGH_FD_OBJECTS;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
    create(c, OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_BED;
    create(c, OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_BED | OOA_MPEGH_FD_OBJECTS;
    create(c, OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_OBJECTS;
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    memset(config, 0, sizeof(config));
    ooa_mpegh_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_mpegh_block, object_updates) - 1;
    push(reader, mixed_first, sizeof(mixed_first), &b, OOA_ABI_MISMATCH, 0);
    CHECK(api.mpegh_finish(reader, &b) == OOA_ABI_MISMATCH);
    CHECK(((const unsigned char*)&b)[END_FIELD(ooa_mpegh_block, object_updates) - 1] == 0xa5);
    b.struct_size = END_FIELD(ooa_mpegh_block, object_updates);
    push(reader, mixed_first, sizeof(mixed_first), &b, OOA_OK, sizeof(mixed_first));
    CHECK(b.epoch == epoch && !b.start_sample && !b.source_byte_offset);
    object_block(&b, 2, 0, 0);
    push(reader, mixed_next, sizeof(mixed_next), &b, OOA_OK, sizeof(mixed_next));
    /* Another reader may decode and close while this block is borrowed. */
    object_packets();
    CHECK(b.start_sample == 1024 && b.source_byte_offset == sizeof(mixed_first) && b.source_bytes == sizeof(mixed_next));
    object_block(&b, 2, 1, 0);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    CHECK(api.mpegh_reset(reader, epoch + 1) == OOA_OK);
    push(reader, mixed_next, sizeof(mixed_next), &b, OOA_UNSUPPORTED, 0);
    CHECK(api.mpegh_reset(reader, epoch + 2) == OOA_OK);
    push(reader, mixed_first, sizeof(mixed_first), &b, OOA_OK, sizeof(mixed_first));
    CHECK(b.epoch == epoch + 2 && !b.start_sample && !b.source_byte_offset);
    object_block(&b, 2, 0, 0);
    api.mpegh_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 74
static void extent(ooa_extent actual, ooa_extent expected) {
    CHECK(actual.width == expected.width && actual.height == expected.height);
    CHECK(fabs(actual.depth - expected.depth) < 1e-12);
}

/* fixtures/mpegh_spread.py pair(). Each row gives both signals' targets.
   The first AU is fully trimmed. Its final targets seed the next AU. */
static void spread_block(const ooa_mpegh_block* b, unsigned au) {
    static const ooa_extent targets[][2] = {
        {{0, 0, 0}, {180, 90, 15.5}},
        {{180, 90, 15.5}, {0, 0, 0}},
        {{25.5, 9, 0.1299605249474366}, {60, 60, 1.5}}
    };
    static const unsigned rows[][4] = {{0, 0, 1, 1}, {1, 0, 2, 2}};
    static const unsigned times[] = {0, 256, 768, 1024};
    const ooa_mpegh_object_point position = {30, 0, 2, 1};
    check_view(b, sizeof(*b));
    CHECK(b->access_unit == au && b->independent == !au && !b->start_sample);
    CHECK(b->trim_start == (au ? 96 : 1024) && b->frames == 1024 - b->trim_start);
    CHECK((b->pcm != NULL) == (b->frames != 0));
    CHECK(b->channels == 4 && b->cicp_layout == 2 && b->object_count == 2);
    CHECK(b->object_update_count == 6 && b->object_updates && b->object_spreads);
    CHECK(!b->uniform_spread && !b->reserved_after_spread);
    for (unsigned i = 0; i < 6; ++i) {
        const unsigned slot = i / 2, object = i % 2;
        const ooa_mpegh_object_update* u = &b->object_updates[i];
        CHECK(u->signal_index == 2 + object);
        CHECK(u->begin_sample == times[slot] && u->end_sample == times[slot + 1]);
        point(u->first, position);
        point(u->last, position);
        extent(b->object_spreads[i].first, targets[rows[au][slot]][object]);
        extent(b->object_spreads[i].last, targets[rows[au][slot + 1]][object]);
    }
    for (unsigned ch = 0; ch < b->channels; ++ch) cosine_signal(b, ch, 4 + ch);
}

static void spread_packets(void) {
    static const uint8_t config[] = {
        0x38, 0x10, 13, 0x0c, 0x19, 0x00, 0x82, 0x02, 0x21, 0x32, 0x01, 0xa9, 0x10, 0x60, 0x00, 0x00
    };
    static const uint8_t first[] = {
        0x58, 0x10, 38, 0x88, 0x12, 0x2d, 0x00, 0xd9, 0xd6, 0x80, 0x5d, 0x9c, 0x42, 0x5a, 0x28,
        0x80, 0xb2, 0x80, 0x00, 0x00, 0xf1, 0xef, 0x68, 0xa2, 0x02, 0xca, 0x03, 0xc7, 0xbc, 0x00,
        0x00, 0x05, 0xa0, 0x10, 0x0e, 0xb8, 0xb4, 0x02, 0x01, 0xb7, 0xf8
    };
    static const uint8_t next[] = {
        0x58, 0x10, 37, 0x08, 0x12, 0x2e, 0x00, 0x56, 0x5c, 0x00, 0xd2, 0x84, 0xe7, 0x86, 0x23,
        0x16, 0x3e, 0x17, 0x8b, 0xd7, 0xac, 0x50, 0x06, 0x40, 0x44, 0x63, 0x14, 0x01, 0x90, 0x28,
        0xa3, 0x0b, 0x80, 0x20, 0x0b, 0xc2, 0xe0, 0x08, 0x03, 0x6c
    };
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM,
                          .required_flags = OOA_MPEGH_FD_OBJECTS};
    ooa_mpegh_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = sizeof(b);
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    push(reader, config, sizeof(config), &b, OOA_UNSUPPORTED, 0);
    api.mpegh_destroy(reader);

    c.required_flags |= OOA_MPEGH_FD_SPREAD;
    reader = create(c, OOA_OK);
    push(reader, config, sizeof(config), &b, OOA_NEED_INPUT, sizeof(config));
    push(reader, stream + 26, 6, &b, OOA_NEED_INPUT, 6);
    push(reader, first, sizeof(first), &b, OOA_OK, sizeof(first));
    spread_block(&b, 0);
    push(reader, stream + 10, 6, &b, OOA_NEED_INPUT, 6);
    push(reader, next, 3, &b, OOA_NEED_INPUT, 3);
    /* A short view must preserve both the partial packet and the predictor. */
    b.struct_size = END_FIELD(ooa_mpegh_block, object_spreads) - 1;
    push(reader, next + 3, sizeof(next) - 3, &b, OOA_ABI_MISMATCH, 0);
    CHECK(api.mpegh_finish(reader, &b) == OOA_ABI_MISMATCH);
    b.struct_size = sizeof(b);
    push(reader, next + 3, sizeof(next) - 3, &b, OOA_OK, sizeof(next) - 3);
    spread_block(&b, 1);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}

static void spread(unsigned enabled) {
    /* fixtures/mpegh_spread.py single(120), single(0), single(121). */
    static const uint8_t config[] = {0x0c, 0x19, 0x00, 0x80, 0x40, 0x2d, 0x44, 0xc8, 0x00};
    static const uint8_t wide[] = {0xc0, 0xb1, 0x40, 0x19, 0x07, 0x80, 0x05, 0xa0, 0x10, 0x0e, 0xb8};
    static const uint8_t zero[] = {0xc0, 0xb1, 0x40, 0x19, 0x00, 0x00, 0x05, 0xa0, 0x10, 0x0e, 0xb8};
    static const uint8_t beyond[] = {0xc0, 0xb1, 0x40, 0x19, 0x07, 0x90, 0x05, 0xa0, 0x10, 0x0e, 0xb8};
    const uint32_t flags = OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_SPREAD;
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_MPEGH_FD_SPREAD};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_ACCESS_UNIT, .required_flags = flags,
                          .raw_config = config, .raw_config_bytes = sizeof(config)};
    if (api.abi_minor < 74) {
        CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.required_flags = OOA_MPEGH_FD_SPREAD;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_SPREAD;
    create(c, OOA_INVALID_ARGUMENT);
    c.required_flags = OOA_MPEGH_FD_BED | OOA_MPEGH_FD_SPREAD;
    create(c, OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_BED | flags;
    create(c, OOA_UNSUPPORTED);
    c.required_flags = flags;
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_mpegh_block, object_updates);
    push(reader, wide, sizeof(wide), &b, OOA_ABI_MISMATCH, 0);
    b.struct_size = END_FIELD(ooa_mpegh_block, object_spreads);
    push(reader, wide, sizeof(wide), &b, OOA_OK, sizeof(wide));
    check_view(&b, END_FIELD(ooa_mpegh_block, object_spreads));
    CHECK(!b.access_unit && !b.source_byte_offset && b.frames == 1024 && b.channels == 1 && b.pcm);
    CHECK(b.object_count == 1 && b.object_update_count == 1 && b.object_updates && !b.object_updates[0].signal_index);
    CHECK(b.uniform_spread == 1 && !b.reserved_after_spread && b.object_spreads);
    const ooa_extent uniform = {180, 0, 0};
    extent(b.object_spreads[0].first, uniform);
    extent(b.object_spreads[0].last, uniform);
    cosine_signal(&b, 0, 6);
    push(reader, beyond, sizeof(beyond), &b, OOA_UNSUPPORTED, 0);
    CHECK(api.mpegh_finish(reader, &b) == OOA_UNSUPPORTED);
    CHECK(api.mpegh_reset(reader, epoch) == OOA_OK);
    push(reader, zero, sizeof(zero), &b, OOA_OK, sizeof(zero));
    CHECK(b.epoch == epoch && !b.access_unit && b.uniform_spread == 1 && b.object_spreads);
    const ooa_extent none = {0, 0, 0};
    extent(b.object_spreads[0].first, none);
    extent(b.object_spreads[0].last, none);
    api.mpegh_destroy(reader);

    c.required_flags = OOA_MPEGH_FD_OBJECTS;
    reader = create(c, OOA_OK);
    push(reader, zero, sizeof(zero), &b, OOA_OK, sizeof(zero));
    CHECK(b.object_update_count == 1 && b.object_updates && !b.uniform_spread && !b.object_spreads);
    push(reader, wide, sizeof(wide), &b, OOA_UNSUPPORTED, 0);
    api.mpegh_destroy(reader);
    spread_packets();
}
#endif

#if OOA_ABI_MINOR >= 118
static void grouped_spread_block(const ooa_mpegh_block* b, unsigned au) {
    /* XY repeats its schedule from its previous endpoint. Z moves independently. */
    static const struct {
        unsigned signal, begin, end;
        int first[2], last[2];
    } ramps[] = {
        {2,   0,  256, { 30, -30}, { 30,  30}},
        {3,   0,  256, {-30,  30}, {-30, -30}},
        {4,   0, 1024, {-30, -30}, {-30,  30}},
        {2, 256,  768, { 30,  30}, {-30, -30}},
        {3, 256,  768, {-30, -30}, { 30,  30}},
        {2, 768, 1024, {-30, -30}, {-30, -30}},
        {3, 768, 1024, { 30,  30}, { 30,  30}},
    };
    const ooa_extent xy = {25.5, 9, 0.1299605249474366}, z = {27, 0, 0};
    CHECK(b->epoch == epoch && b->access_unit == au && b->independent == !au && b->start_sample == 1024 * au);
    CHECK(b->frames == 1024 && b->pcm && b->channels == 5 && b->cicp_layout == 2 && b->object_count == 3);
    CHECK(!b->uniform_spread && b->uniform_spread_mask == 4); /* Z is object 2, PCM signal 4. */
    CHECK(b->object_update_count == sizeof(ramps) / sizeof(ramps[0]) && b->object_updates && b->object_spreads);
    for (unsigned i = 0; i < b->object_update_count; ++i) {
        const ooa_mpegh_object_update* u = &b->object_updates[i];
        CHECK(u->signal_index == ramps[i].signal && u->begin_sample == ramps[i].begin && u->end_sample == ramps[i].end);
        const double gain = u->signal_index == 3 ? pow(10., -6. / 20.) : 1.;
        point(u->first, (ooa_mpegh_object_point){ramps[i].first[au], 0, 1, gain});
        point(u->last, (ooa_mpegh_object_point){ramps[i].last[au], 0, 1, gain});
        const ooa_extent expected = u->signal_index == 4 ? z : xy;
        extent(b->object_spreads[i].first, expected);
        extent(b->object_spreads[i].last, expected);
    }
    for (unsigned ch = 0; ch < b->channels; ++ch) cosine_signal(b, ch, 4 + ch);
}

static void grouped_spread(unsigned enabled) {
    /* fixtures/mpegh_oam.py grouped(bed=True, nonuniform=True, z_nonuniform=False, uniform_width=18). */
    static const uint8_t config[] = {
        0x0c, 0x19, 0x40, 0x84, 0x02, 0x21, 0x20, 0x42, 0x01, 0xa9, 0x30, 0x60, 0x08, 0x06,
        0xa3, 0x04, 0x6c, 0x00
    };
    static const uint8_t first[] = {
        0x88, 0x12, 0x2d, 0x00, 0xd9, 0xd6, 0x80, 0x5d, 0x9c, 0x42, 0x3e, 0x0a, 0x76, 0x20,
        0x26, 0x20, 0x29, 0x22, 0x31, 0x67, 0x60, 0xa2, 0x02, 0x62, 0x02, 0x92, 0x23, 0x10,
        0x81, 0x22, 0xd0, 0x0e, 0xba, 0xd0, 0x0d, 0xbf, 0xcf, 0xd8, 0x01, 0xa0, 0x25, 0x40,
        0xb4, 0x02, 0x01, 0xe0, 0xc0
    };
    static const uint8_t next[] = {
        0x08, 0x12, 0x2e, 0x00, 0x56, 0x5c, 0x00, 0xd2, 0x08, 0x12, 0x2e, 0x00, 0x5e, 0x5c,
        0x00, 0xdb, 0x40, 0x66, 0xd4, 0x07, 0x85, 0xc0, 0x10, 0x06, 0x20
    };
    const uint32_t flags = OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_SPREAD;
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_MPEGH_FD_SPREAD,
                              .required_flags = OOA_MPEGH_FD_GROUP_SPREAD};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_ACCESS_UNIT, .epoch = epoch,
                          .raw_config = config, .raw_config_bytes = sizeof(config), .required_flags = flags};
    create(c, OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_GROUP_SPREAD;
    create(c, OOA_UNSUPPORTED);
    c.required_flags = flags | OOA_MPEGH_FD_GROUP_SPREAD;
    if (api.abi_minor < 118) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    q.feature = OOA_CAP_MPEGH_FD_OBJECTS;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    q.feature = OOA_CAP_MPEGH_FD_SPREAD;
    q.required_flags = c.required_flags;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    const uint32_t minimum = END_FIELD(ooa_mpegh_block, uniform_spread_mask);
    for (unsigned au = 0; au < 2; ++au) {
        const uint8_t* data = au ? next : first;
        const uint32_t bytes = au ? sizeof(next) : sizeof(first);
        const uint32_t short_size = au ? minimum - 1 : END_FIELD(ooa_mpegh_block, hoa_normalization);
        const uint32_t capacity = au ? minimum : sizeof(ooa_mpegh_block);
        ooa_mpegh_block b;
        memset(&b, 0xa5, sizeof(b));
        b.struct_size = short_size;
        push(reader, data, bytes, &b, OOA_ABI_MISMATCH, 0);
        CHECK(api.mpegh_finish(reader, &b) == OOA_ABI_MISMATCH);
        CHECK(((const unsigned char*)&b)[short_size] == 0xa5);
        b.struct_size = capacity;
        push(reader, data, bytes, &b, OOA_OK, bytes);
        check_view(&b, capacity);
        CHECK(b.source_byte_offset == (au ? sizeof(first) : 0) && b.source_bytes == bytes);
        grouped_spread_block(&b, au);
#if OOA_ABI_MINOR >= 129
        if (api.abi_minor >= 129 && !au) CHECK(!b.bed_group_start_mask);
#endif
    }
    api.mpegh_destroy(reader);

#if OOA_ABI_MINOR >= 129
    if (api.abi_minor >= 129) {
        c.required_flags |= OOA_MPEGH_FD_BED_GROUPS;
        reader = create(c, OOA_OK);
        ooa_mpegh_block b = {.struct_size = minimum};
        push(reader, first, sizeof(first), &b, OOA_ABI_MISMATCH, 0);
        b.struct_size = sizeof(b);
        push(reader, first, sizeof(first), &b, OOA_OK, sizeof(first));
        CHECK(b.bed_group_start_mask == 1);
        grouped_spread_block(&b, 0);
        api.mpegh_destroy(reader);
    }
#endif

    /* Two uniform objects after a stereo bed. Only opted-in readers get a mask. */
    c.raw_config = mixed_config;
    c.raw_config_bytes = sizeof(mixed_config);
    for (unsigned opt = 0; opt < 2; ++opt) {
        c.required_flags = flags | (opt ? OOA_MPEGH_FD_GROUP_SPREAD : 0);
        reader = create(c, OOA_OK);
        ooa_mpegh_block b = {.struct_size = sizeof(b)};
        push(reader, mixed_first, sizeof(mixed_first), &b, OOA_OK, sizeof(mixed_first));
        CHECK(b.written_size >= minimum && b.uniform_spread == 1 && b.uniform_spread_mask == (opt ? 3u : 0u));
        api.mpegh_destroy(reader);
    }
}
#endif

#if OOA_ABI_MINOR >= 76
/* fixtures/mpegh_hoa.py config(), frames() and reference(). The dependent
   AU uses both the spectral overlap and the previous HOA gain exponents. */
static void hoa_first_order(ooa_mpegh_config c) {
    static const uint8_t first[] = {
        0xc0, 0x96, 0x51, 0x2b, 0x0c, 0x02, 0x04, 0x8b, 0x40, 0x36, 0x75, 0xa0,
        0x17, 0x67, 0x05, 0xa0, 0x10, 0x0e, 0xb8, 0xb4, 0x02, 0x01, 0xb7, 0xf8
    };
    static const uint8_t next[] = {
        0x40, 0x48, 0xd1, 0x02, 0x04, 0x8b, 0x80, 0x15, 0x97, 0x00,
        0x34, 0x8b, 0x80, 0x20, 0x0b, 0xc2, 0xe0, 0x08, 0x03, 0x6c
    };
    static const unsigned probes[] = {0, 321, 1023};
    static const double acn[][3][4] = {
        {{-0.000016790845, -0.000016912774, 0.000048563397, 0.000080196509},
         {-0.028767864349, -0.000620351847, 0.035444115116, 0.027196224940},
         {0.013985068442, 0.022050824893, -0.109429374135, -0.081637261195}},
        {{0.000048022553, 0.024129851485, -0.102633980115, -0.103892203501},
         {-0.017479522018, 0.016640396597, 0.111002744580, -0.017034074964},
         {-0.022619894829, 0.001305685519, -0.192858189992, -0.108137382985}}
    };
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b;
    const uint32_t minimum = END_FIELD(ooa_mpegh_block, hoa_normalization);
    for (unsigned au = 0; au < 2; ++au) {
        const uint8_t* data = au ? next : first;
        const uint32_t size = au ? sizeof(next) : sizeof(first);
        const uint32_t short_size = au ? minimum - 1 : END_FIELD(ooa_mpegh_block, object_spreads);
        memset(&b, 0xa5, sizeof(b));
        b.struct_size = short_size;
        push(reader, data, size, &b, OOA_ABI_MISMATCH, 0);
        CHECK(api.mpegh_finish(reader, &b) == OOA_ABI_MISMATCH);
        CHECK(((const unsigned char*)&b)[short_size] == 0xa5);
        b.struct_size = minimum;
        push(reader, data, size, &b, OOA_OK, size);
        check_view(&b, minimum);
        CHECK(b.epoch == epoch && b.access_unit == au && b.independent == !au && b.start_sample == 1024 * au);
        CHECK(b.source_byte_offset == (au ? sizeof(first) : 0) && b.source_bytes == size);
        CHECK(b.sample_rate == 48000 && b.frames == 1024 && b.channels == 4 && b.pcm);
        CHECK(b.hoa_order == 1 && b.hoa_normalization == OOA_HOA_N3D);
        CHECK(!b.cicp_layout && !b.cicp_speakers && !b.speaker_roles && !b.object_count);
        CHECK(!b.object_update_count && !b.object_updates && !b.uniform_spread && !b.object_spreads);
        for (unsigned i = 0; i < 3; ++i)
            for (unsigned ch = 0; ch < 4; ++ch)
                CHECK(fabs(b.pcm[4 * probes[i] + ch] - acn[au][i][ch]) < 5e-8);
    }
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}

static void bed_hoa(unsigned enabled) {
    /* fixtures/mpegh_hoa.py config(level=11, beds=(1,), reference=1).
       A centre cosine at bin 12 precedes the four fixed transports. */
    static const uint8_t config[] = {
        0x0b, 0x19, 0x00, 0x42, 0x00, 0x63, 0x40, 0x1b, 0xa8, 0x45, 0x66, 0x11, 0x30, 0x00, 0x80, 0x00, 0x00
    };
    static const uint8_t first[] = {
        0x96, 0x80, 0x40, 0x3d, 0x9a, 0x04, 0xb2, 0x89, 0x58, 0x60, 0x10, 0x24, 0x5a, 0x01, 0xb3,
        0xad, 0x00, 0xbb, 0x38, 0x2d, 0x00, 0x80, 0x75, 0xc5, 0xa0, 0x10, 0x0d, 0xbf, 0xc0
    };
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_MPEGH_FD_HOA,
                              .required_flags = OOA_MPEGH_FD_BED};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_ACCESS_UNIT,
                          .required_flags = OOA_MPEGH_FD_BED | OOA_MPEGH_FD_HOA,
                          .raw_config = config, .raw_config_bytes = sizeof(config)};
    if (api.abi_minor < 131) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    const uint32_t minimum = END_FIELD(ooa_mpegh_block, hoa_normalization);
    ooa_mpegh_block b = {.struct_size = minimum - 1};
    push(reader, first, sizeof(first), &b, OOA_ABI_MISMATCH, 0);
    b.struct_size = minimum;
    push(reader, first, sizeof(first), &b, OOA_OK, sizeof(first));
    CHECK(b.channels == 5 && b.frames == 1024 && b.cicp_layout == 1 && b.cicp_speakers[0] == 2);
    CHECK(b.speaker_roles[0] == OOA_CENTRE && b.hoa_order == 1 && b.hoa_normalization == OOA_HOA_N3D);
    cosine_signal(&b, 0, 12);
    CHECK(fabs(b.pcm[5 * 321 + 1] + 0.028767864349) < 5e-8);
    CHECK(fabs(b.pcm[5 * 1023 + 4] + 0.081637261195) < 5e-8);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);

#if OOA_ABI_MINOR >= 77
    /* Same input with embedded MAE. Group 48 owns the centre and
       group 77 owns all four ACNs through metadata element 1. */
    static const uint8_t interactive[] = {
        0x0b, 0x19, 0x00, 0x42, 0x00, 0x63, 0x40, 0x1b, 0xa8, 0x45, 0x66, 0x11, 0x30, 0x00, 0x80, 0x00,
        0x04, 0x3e, 0xc3, 0x41, 0x30, 0xdd, 0x50, 0x00, 0x02, 0x6e, 0xea, 0x80, 0x00, 0x20, 0x00, 0x01
    };
    c.required_flags |= OOA_MPEGH_FD_MAE;
    c.raw_config = interactive;
    c.raw_config_bytes = sizeof(interactive);
    if (api.abi_minor < 133) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    reader = create(c, OOA_OK);
    ooa_mpegh_interaction view = {.struct_size = sizeof(view)};
    CHECK(api.mpegh_interaction(reader, &view) == OOA_OK && view.group_count == 2);
    CHECK(view.groups[0].signal_mask == 1 && view.groups[1].signal_mask == 2);
    ooa_mpegh_control mute = {.id = 77, .fields = OOA_MPEGH_SET_ON, .on = 0};
    ooa_mpegh_selection selection = {.struct_size = sizeof(selection), .preset_id = OOA_MPEGH_NONE,
                                     .control_count = 1, .controls = &mute};
    CHECK(api.mpegh_select(reader, &selection) == OOA_OK);
    push(reader, first, sizeof(first), &b, OOA_OK, sizeof(first));
    CHECK(b.channels == 5 && b.frames == 1024 && b.hoa_order == 1);
    cosine_signal(&b, 0, 12);
    for (unsigned n = 0; n < b.frames; ++n)
        for (unsigned acn = 0; acn < 4; ++acn) CHECK(b.pcm[n * 5 + 1 + acn] == 0);
    api.mpegh_destroy(reader);
#endif
}

static void object_hoa(unsigned enabled) {
    /* An object at +30 degrees carries MDCT bin 12. The four fixed
       transports match hoa_first_order() and start at PCM slot 1. */
    static const uint8_t config[] = {
        0x0b, 0x19, 0x40, 0x82, 0x40, 0xc6, 0xad, 0x44, 0xc8, 0x03,
        0x75, 0x08, 0xac, 0xc2, 0x26, 0x00, 0x10, 0x00, 0x00, 0x00
    };
    static const uint8_t first[] = {
        0xc0, 0xb1, 0x40, 0x0d, 0x00, 0x00, 0x05, 0xa0, 0x10, 0x0f, 0x66, 0x81,
        0x2c, 0xa2, 0x56, 0x18, 0x04, 0x09, 0x16, 0x80, 0x6c, 0xeb, 0x40, 0x2e,
        0xce, 0x0b, 0x40, 0x20, 0x1d, 0x71, 0x68, 0x04, 0x03, 0x6f, 0xf0
    };
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_MPEGH_FD_HOA,
                              .required_flags = OOA_MPEGH_FD_OBJECTS};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_ACCESS_UNIT,
                          .required_flags = OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_HOA,
                          .raw_config = config, .raw_config_bytes = sizeof(config)};
    CHECK(api.query_capability(&q, &info) == (api.abi_minor < 132 ? OOA_UNSUPPORTED : OOA_OK));
    if (api.abi_minor >= 132) CHECK(info.supported == enabled);
    if (!enabled || api.abi_minor < 132) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    for (unsigned spread = 0; spread < 2; ++spread) {
        uint32_t minimum = END_FIELD(ooa_mpegh_block, hoa_normalization);
#if OOA_ABI_MINOR >= 118
        if (spread) {
            c.required_flags |= OOA_MPEGH_FD_SPREAD | OOA_MPEGH_FD_GROUP_SPREAD;
            minimum = END_FIELD(ooa_mpegh_block, uniform_spread_mask);
        }
#else
        if (spread) break;
#endif
        ooa_mpegh_reader* reader = create(c, OOA_OK);
        ooa_mpegh_block b = {.struct_size = minimum - 1};
        push(reader, first, sizeof(first), &b, OOA_ABI_MISMATCH, 0);
        b.struct_size = minimum;
        push(reader, first, sizeof(first), &b, OOA_OK, sizeof(first));
        CHECK(b.channels == 5 && b.frames == 1024 && !b.speaker_roles && !b.cicp_speakers);
        CHECK(b.object_count == 1 && b.object_update_count == 1 && b.object_updates[0].signal_index == 0);
        CHECK(b.object_updates[0].last.azimuth == 30 && b.hoa_order == 1 && b.hoa_normalization == OOA_HOA_N3D);
#if OOA_ABI_MINOR >= 118
        if (spread) CHECK(b.object_spreads && b.uniform_spread_mask == 1);
#endif
        cosine_signal(&b, 0, 12);
        CHECK(fabs(b.pcm[5 * 321 + 1] + 0.028767864349) < 5e-8);
        CHECK(fabs(b.pcm[5 * 1023 + 4] + 0.081637261195) < 5e-8);
        api.mpegh_destroy(reader);
    }
}

static void hoa(unsigned enabled) {
    bed_hoa(enabled);
    object_hoa(enabled);
    static const uint8_t config[] = {
        0x0c, 0x19, 0x01, 0x80, 0xc6, 0x6d, 0xd4, 0x22, 0xb3, 0x08, 0x98, 0x00, 0x40, 0x00, 0x00
    };
    const uint32_t features[] = {OOA_CAP_MPEGH_FD_HOA, OOA_CAP_MPEGH_FD_ELEMENT_LENGTHS};
    for (unsigned i = 0; i < sizeof(features) / sizeof(features[0]); ++i) {
        ooa_capability_query query = {.struct_size = sizeof(query), .feature = features[i]};
        ooa_capability_info info = {.struct_size = sizeof(info)};
        if (api.abi_minor < 76) {
            CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
            continue;
        }
        CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
        query.required_flags = OOA_MPEGH_FD_HOA;
        CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
    }
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_ACCESS_UNIT, .epoch = epoch,
                          .raw_config = config, .raw_config_bytes = sizeof(config)};
    create(c, OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_HOA;
    if (api.abi_minor < 76 || !enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    ooa_mpegh_config mixed = {.struct_size = sizeof(mixed), .input_mode = OOA_BYTE_STREAM};
    const uint32_t modes[] = {OOA_MPEGH_FD_SPREAD, OOA_MPEGH_FD_BED | OOA_MPEGH_FD_SPREAD,
                              OOA_MPEGH_FD_BED | OOA_MPEGH_FD_OBJECTS};
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        mixed.required_flags = OOA_MPEGH_FD_HOA | modes[i];
        create(mixed, OOA_UNSUPPORTED);
    }
    hoa_first_order(c);
#if OOA_ABI_MINOR >= 82
    if (api.abi_minor >= 82) {
        c.required_flags |= OOA_MPEGH_FD_HOA_HIGHER;
        hoa_first_order(c);
    }
#endif
}
#endif

#if OOA_ABI_MINOR >= 82
_Static_assert(OOA_CAP_MPEGH_FD_HOA_HIGHER == 47 && OOA_MPEGH_FD_HOA_HIGHER == 256u,
               "ABI 1.82 MPEG-H higher order identifiers");

static void higher_frame(unsigned order, const uint8_t* config, uint32_t length,
                         const uint8_t* au, uint32_t size, const double* acn) {
    ooa_mpegh_config c = {.struct_size = END_FIELD(ooa_mpegh_config, raw_config_bytes),
                          .input_mode = OOA_ACCESS_UNIT, .epoch = epoch, .required_flags = OOA_MPEGH_FD_HOA,
                          .raw_config = config, .raw_config_bytes = length};
    create(c, OOA_UNSUPPORTED);
    c.required_flags |= OOA_MPEGH_FD_HOA_HIGHER;
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_mpegh_block, object_spreads);
    push(reader, au, size, &b, OOA_ABI_MISMATCH, 0);
    CHECK(api.mpegh_finish(reader, &b) == OOA_ABI_MISMATCH);
    b.struct_size = END_FIELD(ooa_mpegh_block, hoa_normalization);
    push(reader, au, size, &b, OOA_OK, size);
    check_view(&b, END_FIELD(ooa_mpegh_block, hoa_normalization));
    CHECK(b.epoch == epoch && b.independent && !b.access_unit && !b.start_sample && b.source_bytes == size);
    CHECK(b.frames == 1024 && b.sample_rate == 48000 && b.pcm && b.channels == (order + 1) * (order + 1));
    CHECK(b.hoa_order == order && b.hoa_normalization == OOA_HOA_N3D);
    CHECK(!b.cicp_layout && !b.cicp_speakers && !b.speaker_roles && !b.object_count && !b.object_updates);
    const unsigned probes[] = {321, 1023};
    for (unsigned i = 0; i < 2; ++i)
        for (unsigned ch = 0; ch < b.channels; ++ch)
            CHECK(fabs(b.pcm[probes[i] * b.channels + ch] - acn[i * b.channels + ch]) < 5e-7);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}

/* fixtures/mpegh_hoa_higher.py config(), frames()[0] and reference().
   The independent Legendre projection uses ideal symmetric nodes. */
static void higher_hoa(unsigned enabled) {
    static const uint8_t config2[] = {
        0x0c, 0x19, 0x00, 0x80, 0xd0, 0xed, 0xd0, 0x43, 0xb2, 0xce, 0x30, 0x00, 0x00,
        0x00, 0x40, 0x10, 0x00, 0x00
    };
    static const uint8_t au2[] = {
        0xc1, 0x30, 0xf0, 0x0a, 0x09, 0x9e, 0x2a, 0xa7, 0x4b, 0x08, 0x05, 0x00, 0x04,
        0x3a, 0x8a, 0x00, 0x08, 0x62, 0x28, 0x00, 0x22, 0xb1, 0x40, 0x01, 0x13, 0x08,
        0x12, 0x2d, 0x00, 0xd9, 0xd6, 0x80, 0x5d, 0x9c, 0x08, 0x12, 0x2d, 0x00, 0xeb,
        0xad, 0x00, 0xdb, 0xfc, 0x2d, 0x00, 0x80, 0x78, 0x30
    };
    static const double acn2[] = {
        -0.0327844839, -0.0314833527, 0.0002018687, -0.0261521007, -0.0181639358,
        0.0082189110, 0.0215293967, -0.0213567259, -0.0056176387,
        0.0369058795, 0.1099846548, -0.0230545571, 0.0779316715, 0.1265909971,
        -0.0199247186, -0.0137839134, 0.0113176704, -0.0109251662
    };
    static const uint8_t config3[] = {
        0x0d, 0x19, 0x00, 0x80, 0xdf, 0x4d, 0xd4, 0x64, 0xb2, 0xc9, 0x18, 0x00, 0x00,
        0x00, 0x00, 0x40, 0x10, 0x04, 0x01, 0x00, 0x40, 0x10, 0x00
    };
    static const uint8_t au3[] = {
        0xc2, 0x10, 0x6e, 0x02, 0x51, 0x21, 0xb9, 0x32, 0x5d, 0x89, 0xc4, 0xad, 0xe6,
        0x99, 0xb9, 0x2c, 0xf8, 0x05, 0x00, 0x04, 0x3a, 0x8a, 0x00, 0x08, 0x62, 0x28,
        0x00, 0x22, 0xb1, 0x40, 0x01, 0x13, 0x08, 0x12, 0x2d, 0x00, 0xd9, 0xd6, 0x80,
        0x5d, 0x9c, 0x08, 0x12, 0x2d, 0x00, 0xeb, 0xad, 0x00, 0xdb, 0xfc, 0x10, 0x24,
        0x5a, 0x01, 0xe0, 0xd6, 0x80, 0x76, 0x3d, 0x80, 0x81, 0x22, 0xd0, 0x0f, 0x3a,
        0xb4, 0x03, 0xc2, 0xc0, 0x08, 0x12, 0x2d, 0x00, 0xf6, 0x6b, 0x40, 0x3c, 0xff,
        0x20, 0x81, 0x22, 0xd0, 0x0f, 0x85, 0x68, 0x07, 0xb4, 0x90
    };
    static const double acn3[] = {
        -0.0077822823, -0.0252848446, 0.0066285860, -0.0181055307,
        -0.0291621806, -0.0480471434, 0.0188220968, 0.0509022311,
        -0.0118577780, -0.0485963045, 0.0186777071, -0.0062764381,
        -0.0163982480, 0.0161688257, -0.0302678046, -0.0721773295,
        0.0389234674, -0.0490275917, -0.0652456579, 0.0657413685,
        0.0968819813, -0.0498103654, -0.0453536389, 0.0403498343,
        0.1278403676, 0.2045131674, -0.0100773792, -0.1361800745,
        0.0586507694, -0.0206941426, -0.0272009697, -0.0588163583
    };
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_MPEGH_FD_HOA_HIGHER};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    const uint32_t flags = OOA_MPEGH_FD_HOA | OOA_MPEGH_FD_HOA_HIGHER;
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM, .required_flags = flags};
    if (api.abi_minor < 82) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    q.required_flags = flags;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!enabled) create(c, OOA_UNSUPPORTED);
    c.required_flags = OOA_MPEGH_FD_HOA_HIGHER;
    create(c, OOA_INVALID_ARGUMENT);
    const uint32_t modes[] = {OOA_MPEGH_FD_BED | OOA_MPEGH_FD_MAE, OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_MAE,
                              OOA_MPEGH_FD_MAE};
    for (unsigned i = 0; i < sizeof(modes) / sizeof(*modes); ++i) {
        c.required_flags = flags | modes[i];
        api.mpegh_destroy(create(c, enabled && api.abi_minor >= 133 ? OOA_OK : OOA_UNSUPPORTED));
    }
    if (!enabled) return;
    higher_frame(2, config2, sizeof(config2), au2, sizeof(au2), acn2);
    higher_frame(3, config3, sizeof(config3), au3, sizeof(au3), acn3);
}
#endif

#if OOA_ABI_MINOR >= 83
_Static_assert(OOA_CAP_MPEGH_FD_PREDICTION == 49 && OOA_CAP_MPEGH_FD_HOA_DIRECTIONS == 51 &&
               OOA_MPEGH_FD_HOA_DIRECTIONS == 512u, "ABI 1.83 MPEG-H identifiers");

static void prediction(unsigned enabled) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_MPEGH_FD_PREDICTION};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    if (api.abi_minor < 83) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    q.required_flags = OOA_MPEGH_FD_BED;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!enabled) return;

    /* fixtures/mpegh_prediction.py COMPLEX[0] and reference(). */
    static const uint8_t au[] = {
        0x88, 0x0f, 0xdb, 0xd7, 0x36, 0xa0, 0x00, 0x60, 0xb4, 0x65, 0x44, 0xb4,
        0xa4, 0x02, 0xe4, 0xd4, 0x65, 0x40
    };
    const double probes[][2] = {
        {0.000007355578, 0.000009937450}, {0.006494718351, -0.002134289133}, {-0.009590181100, -0.012956418408}
    };
    ooa_mpegh_config c = {.struct_size = END_FIELD(ooa_mpegh_config, raw_config_bytes),
                          .input_mode = OOA_ACCESS_UNIT, .raw_config = stream + 3, .raw_config_bytes = 7};
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b;
    memset(&b, 0xa5, sizeof(b));
    b.struct_size = END_FIELD(ooa_mpegh_block, pcm);
    push(reader, au, sizeof(au), &b, OOA_OK, sizeof(au));
    check_view(&b, END_FIELD(ooa_mpegh_block, pcm));
    CHECK(b.frames == 1024);
    samples(&b, probes);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}

#if OOA_ABI_MINOR >= 105
/* The FDP capability matches the decoder: a supported build decodes a
   flagged dependent long window, another stops at fdp_data_present. */
static void fdp(unsigned enabled) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_MPEGH_FD_FDP};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    if (api.abi_minor < 105) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported <= enabled);
    const unsigned supported = info.supported;
    q.required_flags = 1;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!enabled) return;

    /* LIMITS[0..1] from fixtures/mpegh_fdp_vectors.py on the stereo
       configuration of stream[]. AU 1 sets fdp_data_present on both channels. */
    static const uint8_t first[] = {
        0x88, 0x56, 0x1b, 0x81, 0xff, 0xfc, 0xf3, 0xfd, 0x00, 0x00, 0x76, 0x2c, 0x67, 0x96, 0x0f, 0xfa, 0x0f, 0xc5,
        0x7b, 0xfd, 0x02, 0x25, 0x5a, 0x30, 0x3f, 0xfe, 0xd0, 0x00, 0x01, 0x70, 0x98, 0x01, 0xce, 0xb2, 0x3d, 0x49,
        0xa2, 0x10, 0xf4, 0x6e, 0xc8,
    };
    static const uint8_t second[] = {
        0x08, 0x56, 0x2b, 0x1c, 0x80, 0x7f, 0xa0, 0x00, 0x0f, 0xc4, 0x76, 0x9d, 0x8f, 0x8d, 0x6c, 0xfe, 0xc8, 0x38,
        0xf4, 0x25, 0x18, 0xbc, 0x1f, 0xff, 0x68, 0x00, 0x00, 0xe6, 0x6e, 0x60, 0xe7, 0xbf, 0xa0,
    };
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_ACCESS_UNIT,
                          .raw_config = stream + 3, .raw_config_bytes = 7};
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    push(reader, first, sizeof(first), &b, OOA_OK, sizeof(first));
    CHECK(b.access_unit == 0 && b.frames == 1024);
    if (supported) {
        push(reader, second, sizeof(second), &b, OOA_OK, sizeof(second));
        CHECK(b.access_unit == 1 && b.frames == 1024);
    } else {
        push(reader, second, sizeof(second), &b, OOA_UNSUPPORTED, 0);
        ooa_diagnostic d = {.struct_size = sizeof(d)};
        CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED);
        CHECK(d.au_known && d.access_unit == 1 && d.message && !strcmp(d.message, "unsupported MPEG-H FDP"));
    }
    api.mpegh_destroy(reader);
}
#endif

static void hoa_directions(unsigned enabled) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_MPEGH_FD_HOA_DIRECTIONS};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    const uint32_t ambient = OOA_MPEGH_FD_HOA | OOA_MPEGH_FD_HOA_HIGHER;
    const uint32_t flags = ambient | OOA_MPEGH_FD_HOA_DIRECTIONS;
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM, .required_flags = flags};
    if (api.abi_minor < 83) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported <= enabled);
    const unsigned directions = info.supported;
    q.required_flags = flags;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!directions) create(c, OOA_UNSUPPORTED);
    const uint32_t partial[] = {0, OOA_MPEGH_FD_HOA, OOA_MPEGH_FD_HOA_HIGHER};
    for (unsigned i = 0; i < sizeof(partial) / sizeof(*partial); ++i) {
        c.required_flags = partial[i] | OOA_MPEGH_FD_HOA_DIRECTIONS;
        create(c, OOA_INVALID_ARGUMENT);
    }
    const uint32_t extra[] = {OOA_MPEGH_FD_BED | OOA_MPEGH_FD_OBJECTS, 1u << 31};
    for (unsigned i = 0; i < sizeof(extra) / sizeof(*extra); ++i) {
        c.required_flags = flags | extra[i];
        create(c, OOA_UNSUPPORTED);
    }
    c.required_flags = flags | OOA_MPEGH_FD_MAE;
    api.mpegh_destroy(create(c, directions && api.abi_minor >= 133 ? OOA_OK : OOA_UNSUPPORTED));
    if (!enabled) return;

    /* fixtures/mpegh_directions.py Field(2, 0, 2), level 11. Slot 0
       points to the zenith, slot 1 carries zeroth-order ambience. */
    static const uint8_t config[] = {
        0x0b, 0x19, 0x00, 0x80, 0xc2, 0x2d, 0xd4, 0x41, 0xb3, 0x03, 0x4c, 0x00, 0x40, 0x00
    };
    static const uint8_t au[] = {
        0xc0, 0x90, 0x01, 0x42, 0x54, 0x02, 0x04, 0x8b, 0x40, 0x36, 0x75, 0xa0, 0x17, 0x67, 0x00
    };
    c.input_mode = OOA_ACCESS_UNIT;
    c.raw_config = config;
    c.raw_config_bytes = sizeof(config);
    c.required_flags = ambient;
    create(c, OOA_UNSUPPORTED);
    c.required_flags = flags;
    if (!directions) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b;
    memset(&b, 0xa5, sizeof(b));
    const uint32_t minimum = END_FIELD(ooa_mpegh_block, hoa_normalization);
    b.struct_size = minimum - 1;
    push(reader, au, sizeof(au), &b, OOA_ABI_MISMATCH, 0);
    CHECK(api.mpegh_finish(reader, &b) == OOA_ABI_MISMATCH);
    b.struct_size = minimum;
    push(reader, au, sizeof(au), &b, OOA_OK, sizeof(au));
    check_view(&b, minimum);
    CHECK(b.hoa_order == 2 && b.hoa_normalization == OOA_HOA_N3D && !b.speaker_roles && !b.object_count);
    CHECK(b.frames == 1024 && b.channels == 9 && b.pcm && !b.access_unit && !b.start_sample);
    const double last[] = {-0.057925277407, 0, -0.076016318329, 0, 0, 0, -0.098136644976, 0, 0};
    for (unsigned acn = 0; acn < 9; ++acn)
        CHECK(fabs(b.pcm[1023 * b.channels + acn] - last[acn]) < 5e-7);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 87
_Static_assert(OOA_CAP_MPEGH_FD_HOA_VECTORS == 56 && OOA_MPEGH_FD_HOA_VECTORS == 1024u,
               "ABI 1.87 scalar vector identifiers");

static void hoa_vectors(unsigned enabled) {
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_MPEGH_FD_HOA_VECTORS};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    const uint32_t ambient = OOA_MPEGH_FD_HOA | OOA_MPEGH_FD_HOA_HIGHER;
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM,
                           .required_flags = ambient | OOA_MPEGH_FD_HOA_VECTORS};
    if (api.abi_minor < 87) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    q.required_flags = OOA_MPEGH_FD_HOA_VECTORS;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    c.required_flags = OOA_MPEGH_FD_HOA | OOA_MPEGH_FD_HOA_VECTORS;
    create(c, OOA_INVALID_ARGUMENT);
    /* fixtures/mpegh_hoa_vectors.py moving(VectorField(2, -1, 2, diff=2)).
       Two transport slots, nine outputs, no direction table or fixed bed.
       The second AU reuses the header and interpolates new weights. */
    static const uint8_t config[] = {
        0x0d, 0x19, 0x00, 0x80, 0xc2, 0x4d, 0xd4, 0x40, 0xb1, 0x0b, 0x4c, 0x00,
        0x00, 0x00
    };
    static const uint8_t first[] = {
        0xc2, 0xd5, 0x4d, 0xaa, 0x8c, 0x03, 0xfe, 0x00, 0x05, 0xfe, 0x05, 0x03,
        0x03, 0xf8, 0x05, 0xfe, 0x05, 0x03, 0x03, 0xfa, 0x80, 0x81, 0x80, 0x05,
        0xa0, 0x10, 0x0d, 0x9c, 0x5a, 0x01, 0x00, 0xbb, 0x38
    };
    static const uint8_t second[] = {
        0x42, 0x84, 0x92, 0x81, 0x40, 0xc0, 0xfe, 0xa0, 0x20, 0x60, 0x11, 0xe4,
        0xfe, 0xa0, 0x20, 0x60, 0x11, 0xe4, 0x5b, 0x55, 0x00, 0x05, 0xa0, 0x10,
        0x0e, 0xce, 0x2d, 0x00, 0x80, 0x6e, 0xce, 0x00
    };
    c.input_mode = OOA_ACCESS_UNIT;
    c.raw_config = config;
    c.raw_config_bytes = sizeof(config);
    c.required_flags = ambient;
    create(c, OOA_UNSUPPORTED);
    c.required_flags |= OOA_MPEGH_FD_HOA_VECTORS;
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b;
    memset(&b, 0xa5, sizeof(b));
    const uint32_t minimum = END_FIELD(ooa_mpegh_block, hoa_normalization);
    b.struct_size = minimum - 1;
    push(reader, first, sizeof(first), &b, OOA_ABI_MISMATCH, 0);
    b.struct_size = minimum;
    push(reader, first, sizeof(first), &b, OOA_OK, sizeof(first));
    check_view(&b, minimum);
    CHECK(b.frames == 1024 && b.channels == 9 && b.hoa_order == 2 && b.hoa_normalization == OOA_HOA_N3D);
    CHECK(fabs(b.pcm[1023 * 9] - 0.1493974807) < 5e-7);
    push(reader, second, sizeof(second), &b, OOA_OK, sizeof(second));
    CHECK(!b.independent && b.start_sample == 1024 && b.frames == 1024 && b.channels == 9);
    static const double midpoint[] = {0.0323005136, -0.0023658136, -0.0602641448, -0.0438310965, -0.0294109484,
                                     0.1289699668, 0.0228619393, -0.0521610307, -0.1325539823};
    for (unsigned acn = 0; acn < 9; ++acn)
        CHECK(fabs(b.pcm[127 * 9 + acn] - midpoint[acn]) < 5e-7);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 77
/* fixtures/mpegh_mae.py STEREO as an MHAS packet (label 5) and embedded()
   as a raw configuration. Preset 9 mutes both slots, 7 locks them at +6 dB. */
static void mae(unsigned enabled) {
    static const uint8_t scene[] = {
        0x78, 0x10, 0x12, 0xc3, 0x40, 0xb0, 0xdd, 0x50, 0x04, 0x04, 0x00,
        0x04, 0x90, 0x03, 0x01, 0xc0, 0x0c, 0x3e, 0x5c, 0x00, 0x40
    };
    static const uint8_t raw[] = {
        0x0b, 0x19, 0x00, 0x80, 0x02, 0x02, 0x01, 0x0f, 0xc0, 0xf0, 0xd0, 0x2c, 0x37, 0x54,
        0x01, 0x01, 0x00, 0x01, 0x24, 0x00, 0xc0, 0x70, 0x03, 0x0f, 0x97, 0x00, 0x10, 0x00
    };
    ooa_capability_query q = {.struct_size = sizeof(q), .feature = OOA_CAP_MPEGH_FD_MAE};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM,
                          .required_flags = OOA_MPEGH_FD_BED | OOA_MPEGH_FD_MAE};
    if (api.abi_minor < 77) {
        CHECK(api.written_size == END_FIELD(ooa_api_v1, mpegh_diagnostic));
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.written_size >= END_FIELD(ooa_api_v1, mpegh_select) && api.mpegh_interaction && api.mpegh_select);
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    q.required_flags = OOA_MPEGH_FD_MAE;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    q.feature = OOA_CAP_MPEGH_FD_HOA;
    CHECK(api.query_capability(&q, &info) == (api.abi_minor >= 133 ? OOA_OK : OOA_UNSUPPORTED));
    if (api.abi_minor >= 133) CHECK(info.supported == enabled);
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    ooa_mpegh_config other = c;
    const uint32_t invalid[] = {0, OOA_MPEGH_FD_BED | OOA_MPEGH_FD_SPREAD,
                                OOA_MPEGH_FD_BED | OOA_MPEGH_FD_OBJECTS};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        other.required_flags = invalid[i] | OOA_MPEGH_FD_MAE;
        create(other, OOA_UNSUPPORTED);
    }
    other.required_flags = OOA_MPEGH_FD_BED;
    ooa_mpegh_reader* r = create(other, OOA_OK);
    ooa_mpegh_interaction view = {.struct_size = sizeof(view)};
    ooa_mpegh_selection s = {.struct_size = sizeof(s), .preset_id = OOA_MPEGH_NONE};
    CHECK(api.mpegh_interaction(r, &view) == OOA_INVALID_STATE);
    CHECK(api.mpegh_select(r, &s) == OOA_INVALID_STATE);
    api.mpegh_destroy(r);

    r = create(c, OOA_OK);
    ooa_mpegh_block b = {.struct_size = END_FIELD(ooa_mpegh_block, speaker_roles)};
    push(r, stream, 10, &b, OOA_NEED_INPUT, 10);
    push(r, scene, sizeof(scene) - 1, &b, OOA_NEED_INPUT, sizeof(scene) - 1);
    CHECK(api.mpegh_interaction(r, &view) == OOA_NEED_INPUT);
    CHECK(api.mpegh_select(r, &s) == OOA_NEED_INPUT);
    push(r, scene + sizeof(scene) - 1, 1, &b, OOA_NEED_INPUT, 1);
    view.struct_size = END_FIELD(ooa_mpegh_interaction, preset_ids) - 1;
    CHECK(api.mpegh_interaction(r, &view) == OOA_ABI_MISMATCH);
    view.struct_size++;
    CHECK(api.mpegh_interaction(r, &view) == OOA_OK && view.written_size == view.struct_size);
    CHECK(view.scene_id == 13 && view.preset_id == 7 && view.group_count == 1 && view.groups);
    CHECK(view.preset_count == 2 && view.preset_ids && view.preset_ids[0] == 9 && view.preset_ids[1] == 7);
    CHECK(view.groups[0].id == 48 && view.groups[0].signal_mask == 3 && view.groups[0].switch_id == OOA_MPEGH_NONE);
    CHECK(view.groups[0].on && view.groups[0].gain_db == 6 && !view.groups[0].allow_gain);

    CHECK(api.mpegh_select(r, &s) == OOA_OK);
    CHECK(api.mpegh_interaction(r, &view) == OOA_OK && view.preset_id == OOA_MPEGH_NONE);
    CHECK(view.groups[0].on && view.groups[0].gain_db == 0 && view.groups[0].allow_gain);
    CHECK(view.groups[0].min_gain_db == -10 && view.groups[0].max_gain_db == 8);
    ooa_mpegh_control gain = {.id = 48, .fields = OOA_MPEGH_SET_GAIN, .gain_db = -6};
    s.control_count = 1;
    CHECK(api.mpegh_select(r, &s) == OOA_INVALID_ARGUMENT);
    s.controls = &gain;
    s.struct_size = END_FIELD(ooa_mpegh_selection, controls) - 1;
    CHECK(api.mpegh_select(r, &s) == OOA_ABI_MISMATCH);
    s.struct_size++;
    CHECK(api.mpegh_select(r, &s) == OOA_OK);
    s.required_flags = 1;
    CHECK(api.mpegh_select(r, &s) == OOA_UNSUPPORTED);
    s.required_flags = 0;
    s.preset_id = 8;
    CHECK(api.mpegh_select(r, &s) == OOA_INVALID_ARGUMENT);
    /* The preset exists but forbids the override. Neither may take effect. */
    s.preset_id = 7;
    CHECK(api.mpegh_select(r, &s) == OOA_INVALID_ARGUMENT);
    CHECK(api.mpegh_interaction(r, &view) == OOA_OK && view.preset_id == OOA_MPEGH_NONE);
    CHECK(view.groups[0].gain_db == -6);
    push(r, stream + 16, 10, &b, OOA_OK, 10);
    CHECK(b.frames == 1024 && b.channels == 2 && b.pcm);
    /* Same last left sample as packets(), with the surviving user gain. */
    CHECK(fabs(b.pcm[2046] - (-0.088320502665 * pow(10.0, -6.0 / 20))) < 5e-8);
    CHECK(api.mpegh_reset(r, epoch) == OOA_OK && api.mpegh_interaction(r, &view) == OOA_NEED_INPUT);
    api.mpegh_destroy(r);

    c.input_mode = OOA_ACCESS_UNIT;
    c.raw_config = raw;
    c.raw_config_bytes = sizeof(raw);
    r = create(c, OOA_OK);
    CHECK(api.mpegh_interaction(r, &view) == OOA_OK && view.preset_id == 7);
    s = (ooa_mpegh_selection){.struct_size = sizeof(s), .preset_id = 9};
    CHECK(api.mpegh_select(r, &s) == OOA_OK);
    CHECK(api.mpegh_reset(r, epoch) == OOA_OK);
    push(r, stream + 19, 7, &b, OOA_OK, 7);
    CHECK(b.epoch == epoch && b.frames == 1024 && b.channels == 2 && b.pcm);
    for (unsigned i = 0; i < b.frames * b.channels; ++i) CHECK(b.pcm[i] == 0);
    CHECK(api.mpegh_finish(r, &b) == OOA_END);
    CHECK(api.mpegh_interaction(r, &view) == OOA_OK && view.preset_id == 9 && !view.groups[0].on);
    CHECK(api.mpegh_select(r, &s) == OOA_INVALID_STATE);
    api.mpegh_destroy(r);
}
#endif

#if OOA_ABI_MINOR >= 78
/* fixtures/mpegh_oam.py config(True) with embedded MAE. Preset 7 enables
   bed 48 except on downmix ID 2. Group 77 controls both object positions. */
static void mae_offsets(unsigned enabled) {
    static const uint8_t raw[] = {
        0x0c, 0x19, 0x00, 0x82, 0x02, 0x21, 0x32, 0x01, 0xa9, 0x10, 0xe4, 0x00, 0x01, 0x0f, 0xc3,
        0xb0, 0xd0, 0x4c, 0x37, 0x54, 0x01, 0x01, 0x01, 0x37, 0x8a, 0x18, 0x53, 0x5e, 0xf5, 0x40,
        0x18, 0x20, 0x04, 0xe0, 0x06, 0x12, 0x18, 0x00, 0x04, 0x42, 0x08, 0x0c, 0x00, 0x06, 0x00
    };
    const uint32_t features[] = {OOA_CAP_MPEGH_FD_MAE_POSITION, OOA_CAP_MPEGH_FD_MAE_DOWNMIX};
    for (unsigned i = 0; i < sizeof(features) / sizeof(features[0]); ++i) {
        ooa_capability_query q = {.struct_size = sizeof(q), .feature = features[i]};
        ooa_capability_info info = {.struct_size = sizeof(info)};
        if (api.abi_minor < 78) CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        else CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == enabled);
    }
    const uint32_t base = OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_MAE;
    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM,
                          .required_flags = base | OOA_MPEGH_FD_MAE_DOWNMIX | OOA_MPEGH_FD_MAE_POSITION};
    if (api.abi_minor < 78 || !enabled) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    const uint32_t invalid[] = {OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_MAE_POSITION,
                                OOA_MPEGH_FD_BED | OOA_MPEGH_FD_MAE_DOWNMIX,
                                OOA_MPEGH_FD_BED | OOA_MPEGH_FD_MAE | OOA_MPEGH_FD_MAE_POSITION};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        c.required_flags = invalid[i];
        create(c, OOA_UNSUPPORTED);
    }
    c.input_mode = OOA_ACCESS_UNIT;
    c.raw_config = raw;
    c.raw_config_bytes = sizeof(raw);
    c.required_flags = base;
    create(c, OOA_UNSUPPORTED); /* Downmix-specific preset requires explicit selection. */
    c.required_flags |= OOA_MPEGH_FD_MAE_DOWNMIX;
    c.struct_size = END_FIELD(ooa_mpegh_config, downmix_id) - 1;
    create(c, OOA_ABI_MISMATCH);
    ++c.struct_size;
    c.downmix_id = 128;
    create(c, OOA_INVALID_ARGUMENT);
    c.downmix_id = 127;
    ooa_mpegh_reader* r = create(c, OOA_OK);
    ooa_mpegh_interaction view = {.struct_size = END_FIELD(ooa_mpegh_interaction, downmix_id) - 1};
    CHECK(api.mpegh_interaction(r, &view) == OOA_ABI_MISMATCH);
    ++view.struct_size;
    CHECK(api.mpegh_interaction(r, &view) == OOA_OK && view.written_size == view.struct_size);
    CHECK(view.downmix_id == 127 && view.group_count == 2 && view.groups && view.groups[0].on);
    ooa_mpegh_control controls[] = {{.id = 48, .fields = OOA_MPEGH_SET_ON, .on = 1},
                                    {.id = 77, .fields = OOA_MPEGH_SET_POSITION}};
    ooa_mpegh_offset positions[] = {{0, 0, 1}, {15, -6, 2}};
    ooa_mpegh_selection s = {.struct_size = sizeof(s), .preset_id = OOA_MPEGH_NONE, .control_count = 2,
                             .controls = controls, .positions = positions};
    CHECK(api.mpegh_select(r, &s) == OOA_UNSUPPORTED);
    api.mpegh_destroy(r);

    c.downmix_id = 2;
    c.required_flags |= OOA_MPEGH_FD_MAE_POSITION;
    r = create(c, OOA_OK);
    view.struct_size = END_FIELD(ooa_mpegh_interaction, positions) - 1;
    CHECK(api.mpegh_interaction(r, &view) == OOA_ABI_MISMATCH);
    ++view.struct_size;
    CHECK(api.mpegh_interaction(r, &view) == OOA_OK && view.downmix_id == 2 && view.group_count == 2);
    CHECK(view.groups && !view.groups[0].on && view.groups[1].id == 77);
    CHECK(view.positions && !view.positions[0].allow_position && view.positions[1].allow_position);
    CHECK(view.positions[1].minimum.azimuth == -15 && view.positions[1].maximum.distance_factor == 2);
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    push(r, mixed_first, sizeof(mixed_first), &b, OOA_OK, sizeof(mixed_first));
    CHECK(b.frames == 1024 && b.channels == 4 && b.pcm);
    for (unsigned i = 0; i < b.frames; ++i) CHECK(b.pcm[4 * i] == 0 && b.pcm[4 * i + 1] == 0);

    s.struct_size = END_FIELD(ooa_mpegh_selection, positions) - 1;
    CHECK(api.mpegh_select(r, &s) == OOA_ABI_MISMATCH);
    ++s.struct_size;
    s.positions = NULL;
    CHECK(api.mpegh_select(r, &s) == OOA_INVALID_ARGUMENT);
    s.positions = positions;
    CHECK(api.mpegh_select(r, &s) == OOA_OK);
    controls[0].on = 0;
    positions[1].distance_factor = 3;
    CHECK(api.mpegh_select(r, &s) == OOA_INVALID_ARGUMENT);
    CHECK(api.mpegh_interaction(r, &view) == OOA_OK && view.groups[0].on);
    CHECK(view.positions[1].current.azimuth == 15 && view.positions[1].current.distance_factor == 2);

    /* The preceding endpoint stays fixed. The new offset applies from the next target. */
    push(r, mixed_next, sizeof(mixed_next), &b, OOA_OK, sizeof(mixed_next));
    CHECK(b.access_unit == 1 && b.frames == 1024 && b.channels == 4 && b.pcm);
    CHECK(b.object_update_count == 4 && b.object_updates);
    point(b.object_updates[1].first, (ooa_mpegh_object_point){-15, 0, 1, 1});
    point(b.object_updates[1].last, (ooa_mpegh_object_point){0, -6, 2, 1});
    point(b.object_updates[2].last, (ooa_mpegh_object_point){22.5, 3, 2, pow(10, -8.0 / 20)});
    point(b.object_updates[3].last, (ooa_mpegh_object_point){-45, 39, 2, 0.1});
    for (unsigned ch = 0; ch < b.channels; ++ch) cosine_signal(&b, ch, 4 + ch);
    api.mpegh_destroy(r);
}
#endif

#if OOA_ABI_MINOR >= 123
static void metadata_at_end(unsigned enabled) {
    /* One SCE, one 1024-sample target. The +1 azimuth update is split
       between two successive dependent AUs, one byte in each. */
    static const uint8_t config[] = {0x0c, 0x19, 0x00, 0x80, 0x40, 0x2d, 0x45, 0xc8, 0x00};
    static const uint8_t seed[] = {0xc0, 0xbc, 0x50, 0x03, 0x40, 0x00, 0x01, 0x68, 0x04, 0x03, 0xae};
    static const uint8_t start[] = {0x40, 0x31, 0x11, 0x68, 0x04, 0x03, 0xd7, 0x00};
    static const uint8_t stop[] = {0x40, 0x2c, 0x01, 0x68, 0x04, 0x03, 0xd7, 0x00};
    ooa_mpegh_config c = {.struct_size = sizeof(c), .required_flags = OOA_MPEGH_FD_METADATA_AT_END,
                          .input_mode = OOA_ACCESS_UNIT, .raw_config = config, .raw_config_bytes = sizeof(config)};
    create(c, OOA_UNSUPPORTED);
    c.required_flags |= OOA_MPEGH_FD_OBJECTS;
    if (!enabled || api.abi_minor < 123) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    push(reader, seed, sizeof(seed), &b, OOA_OK, sizeof(seed));
    push(reader, start, sizeof(start), &b, OOA_OK, sizeof(start));
    CHECK(api.mpegh_finish(reader, &b) == OOA_TRUNCATED);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.mpegh_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_BASE);
    CHECK(d.source_byte_offset == sizeof(seed) + sizeof(start) && d.access_unit == 2 && d.sample == 2048);
    CHECK(api.mpegh_reset(reader, epoch) == OOA_OK);
    push(reader, seed, sizeof(seed), &b, OOA_OK, sizeof(seed));
    /* Reuse the same input buffer immediately after push. */
    uint8_t bytes[sizeof(start)];
    memcpy(bytes, start, sizeof(start));
    push(reader, bytes, sizeof(bytes), &b, OOA_OK, sizeof(bytes));
    CHECK(b.object_update_count == 1 && b.object_updates[0].last.azimuth == 30);
    memcpy(bytes, stop, sizeof(stop));
    push(reader, bytes, sizeof(bytes), &b, OOA_OK, sizeof(bytes));
    CHECK(b.epoch == epoch && b.access_unit == 2 && b.start_sample == 2048 && b.frames == 1024);
    CHECK(b.object_update_count == 1 && b.object_updates[0].first.azimuth == 30 &&
          b.object_updates[0].last.azimuth == 31.5);
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 125
static void object_preroll(void) {
    /* fixtures/mpegh_oam.py: one SCE, one prior AU with targets at
       +30 and -30 degrees, and an independent outer AU omitting OAM. */
    static const uint8_t config[] = {
        0x0c, 0x19, 0x00, 0x80, 0x40, 0x4c, 0xc0, 0xd4, 0x88, 0x72, 0x00, 0x00
    };
    static const uint8_t entry[] = {
        0xc2, 0x40, 0x20, 0x01, 0xf4, 0x13, 0x8a, 0x00, 0x68, 0x00, 0x7d, 0x80,
        0x1a, 0x00, 0x00, 0x5a, 0x01, 0x00, 0xeb, 0x82, 0xd0, 0x08, 0x07, 0x5c
    };
    ooa_mpegh_config c = {.struct_size = sizeof(c), .required_flags = OOA_MPEGH_FD_OBJECTS,
                          .input_mode = OOA_ACCESS_UNIT, .raw_config = config, .raw_config_bytes = sizeof(config)};
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    ooa_mpegh_block b = {.struct_size = sizeof(b)};
    for (unsigned i = 0; i < 2; ++i) {
        push(reader, entry, sizeof(entry), &b, OOA_OK, sizeof(entry));
        CHECK(b.independent && b.preroll_count == 1 && b.access_unit == i && b.start_sample == 1024 * i);
        CHECK(b.frames == 1024 && b.channels == 1 && fabs(b.pcm[321] - 0.01275138009) < 1e-7);
        CHECK(b.object_update_count == 2 && b.object_updates[0].end_sample == 512);
        CHECK(b.object_updates[0].first.azimuth == -30 && b.object_updates[0].last.azimuth == 30);
        CHECK(b.object_updates[1].first.azimuth == 30 && b.object_updates[1].last.azimuth == -30);
    }
    CHECK(api.mpegh_finish(reader, &b) == OOA_END);
    api.mpegh_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 113
static void query_only(unsigned enabled, uint32_t feature, uint32_t flag, unsigned first_minor) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = feature, .required_flags = flag};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    if (api.abi_minor >= first_minor) {
        CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    } else {
        CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
    }
    query.feature = feature == OOA_CAP_MPEGH_FD ? OOA_CAP_MPEGH_FD_BED : OOA_CAP_MPEGH_FD;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
    ooa_mpegh_config config = {.struct_size = sizeof(config), .required_flags = flag,
                               .input_mode = OOA_BYTE_STREAM};
    create(config, OOA_UNSUPPORTED);
}
#endif

int main(int argc, char** argv) {
    CHECK(argc == 2 && (!strcmp(argv[1], "0") || !strcmp(argv[1], "1")));
    const unsigned enabled = argv[1][0] == '1';
    CHECK(ooa_get_api(OOA_ABI_MAJOR, 66, sizeof(api), &api) == OOA_OK);
    CHECK(api.abi_minor >= 66 && api.written_size >= END_FIELD(ooa_api_v1, mpegh_diagnostic));
    CHECK(api.mpegh_create && api.mpegh_destroy && api.mpegh_push && api.mpegh_finish &&
          api.mpegh_reset && api.mpegh_diagnostic);
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_MPEGH_FD};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.feature = OOA_CAP_MPEGH_FD_DEPENDENT;
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.feature = OOA_CAP_MPEGH_FD_SHORT;
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.feature = OOA_CAP_MPEGH_FD_KBD;
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
#if OOA_ABI_MINOR >= 69
    if (api.abi_minor >= 69) {
        query.feature = OOA_CAP_MPEGH_FD_SEPARATE;
        CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    }
#endif
    query.feature = OOA_CAP_MPEGH_FD_TNS;
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    query.required_flags = 1;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
#if OOA_ABI_MINOR >= 70
    if (api.abi_minor >= 70) bed(enabled);
#endif
#if OOA_ABI_MINOR >= 113
    query_only(enabled, OOA_CAP_MPEGH_FD_BED, OOA_MPEGH_FD_BED_22_2_INDEXED, 113);
    query_only(enabled, OOA_CAP_MPEGH_FD, OOA_MPEGH_FD_EARCON, 113);
#endif
#if OOA_ABI_MINOR >= 126
    query_only(enabled, OOA_CAP_MPEGH_FD, OOA_MPEGH_FD_BASELINE, 126);
#endif
#if OOA_ABI_MINOR >= 128
    query_only(enabled, OOA_CAP_MPEGH_FD_HOA_VARIABLE, OOA_MPEGH_FD_METADATA_AT_END, 128);
#endif
#if OOA_ABI_MINOR >= 127
    query_only(enabled, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_GROUP_DOWNMIX, 127);
#endif
#if OOA_ABI_MINOR >= 115
    query_only(enabled, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_PRIORITY, 115);
#endif
#if OOA_ABI_MINOR >= 117
    query_only(enabled, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_GROUPS, 117);
#endif
#if OOA_ABI_MINOR >= 125
    query_only(enabled, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_PREROLL, 125);
    if (enabled && api.abi_minor >= 125) object_preroll();
#endif
#if OOA_ABI_MINOR >= 121
    query_only(enabled, OOA_CAP_MPEGH_FD_SPREAD, OOA_MPEGH_FD_OAM_PRIORITY, 121);
#endif
#if OOA_ABI_MINOR >= 122
    query_only(enabled, OOA_CAP_MPEGH_FD_SPREAD, OOA_MPEGH_FD_FIXED_SPREAD_REFRESH, 122);
#endif
#if OOA_ABI_MINOR >= 120
    bed_equalizer(enabled);
#endif
#if OOA_ABI_MINOR >= 111
    bed_22_2(enabled);
#endif
#if OOA_ABI_MINOR >= 71
    objects(enabled);
#endif
#if OOA_ABI_MINOR >= 123
    metadata_at_end(enabled);
#endif
#if OOA_ABI_MINOR >= 74
    spread(enabled);
#endif
#if OOA_ABI_MINOR >= 118
    grouped_spread(enabled);
#endif
#if OOA_ABI_MINOR >= 129
    query_only(enabled, OOA_CAP_MPEGH_FD_BED, OOA_MPEGH_FD_BED_GROUPS, 129);
    query_only(enabled, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_BED_GROUPS, 129);
    separate_beds(enabled);
#endif
#if OOA_ABI_MINOR >= 76
    hoa(enabled);
#endif
#if OOA_ABI_MINOR >= 82
    higher_hoa(enabled);
#endif
#if OOA_ABI_MINOR >= 83
    prediction(enabled);
    hoa_directions(enabled);
#endif
#if OOA_ABI_MINOR >= 87
    hoa_vectors(enabled);
#endif
#if OOA_ABI_MINOR >= 105
    fdp(enabled);
#endif
#if OOA_ABI_MINOR >= 77
    mae(enabled);
#endif
#if OOA_ABI_MINOR >= 78
    mae_offsets(enabled);
#endif

    ooa_mpegh_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM, .epoch = epoch};
    if (!enabled) {
        create(c, OOA_UNSUPPORTED);
        c.input_mode = OOA_ACCESS_UNIT;
        c.raw_config = stream + 3;
        c.raw_config_bytes = 7;
        create(c, OOA_UNSUPPORTED);
        return 0;
    }
    c.required_flags = 1;
    create(c, OOA_UNSUPPORTED);
    c.required_flags = 0;
    c.input_mode = OOA_ACCESS_UNIT;
    create(c, OOA_INVALID_ARGUMENT);
    c.raw_config = stream + 3;
    c.raw_config_bytes = 7;
    c.struct_size = END_FIELD(ooa_mpegh_config, raw_config_bytes) - 1;
    create(c, OOA_ABI_MISMATCH);
    c.struct_size = sizeof(c);
    c.input_mode = OOA_BYTE_STREAM;
    create(c, OOA_INVALID_ARGUMENT);
    c.struct_size = END_FIELD(ooa_mpegh_config, epoch);
    ooa_mpegh_reader* reader = create(c, OOA_OK);
    packets(reader, epoch, 0);
    errors(reader);
    packets(reader, epoch + 6, 1);
    api.mpegh_destroy(reader);
    raw_samples();
    dependent_history();
    grouped_windows();
    tns_windows();
    return 0;
}
