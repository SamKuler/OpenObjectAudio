// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>

#include <stdio.h>
#include <stdlib.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define INIT(type) {.struct_size = sizeof(type)}

static ooa_api_v1 api;
static const ooa_dts_config config = {
    .struct_size = sizeof(ooa_dts_config), .presentation = OOA_DTS_NATIVE_XLL_V1,
    .epoch = UINT64_C(0x100000003), .start_sample = -717, .source_byte_offset = UINT64_C(0x200000017)
};

typedef struct {
    const char* name;
    unsigned count, channels, samples;
    uint32_t flags[8];
} Sequence;

static const Sequence stereo = {"xll-stereo.dts", 1, 2, 512, {0}};
static const Sequence high = {"xll-96.dts", 3, 2, 1024, {0}};
static const Sequence parallel = {"xll-parallel.dts", 3, 6, 512, {0}};
static const Sequence versions = {"xll-alternate-matrices.dts", 5, 6, 512, {OOA_DTS_HD_XLL_MUTED}};
static const Sequence dual = {"xll-alternate-192.dts", 5, 6, 2048, {OOA_DTS_HD_XLL_MUTED}};
static const Sequence delayed = {"xll-delay.dts", 3, 6, 512, {OOA_DTS_HD_XLL_MUTED}};
static const Sequence switched = {"xll-switch.dts", 8, 8, 512,
    {0, OOA_DTS_HD_XLL_MUTED, OOA_DTS_HD_XLL_FADE_IN, 0,
     OOA_DTS_HD_XLL_MUTED, OOA_DTS_HD_XLL_MUTED, OOA_DTS_HD_XLL_FADE_IN, 0}};

static uint8_t data[192 * 1024];
static uint32_t offsets[9];

static uint32_t load(const char* dir, const char* name) {
    char path[4096];
    const int n = snprintf(path, sizeof(path), "%s/%s", dir, name);
    CHECK(n > 0 && (size_t)n < sizeof(path));
    FILE* file = fopen(path, "rb");
    CHECK(file);
    const size_t count = fread(data, 1, sizeof(data), file);
    CHECK(count && feof(file) && !ferror(file) && fclose(file) == 0);
    return (uint32_t)count;
}

// The fixtures use short ExSS headers. Read their declared packet lengths
// without counting bytes retained by the framer as lookahead.
static void index_packets(const char* dir, const Sequence* stream) {
    const uint32_t size = load(dir, stream->name);
    for (unsigned i = 0; i < stream->count; ++i) {
        CHECK(size - offsets[i] >= 9);
        const uint8_t* b = data + offsets[i];
        const uint32_t bytes = 1 + (((b[6] & 31u) << 11) | (b[7] << 3) | (b[8] >> 5));
        offsets[i + 1] = offsets[i] + bytes;
        CHECK(offsets[i + 1] <= size);
    }
    CHECK(offsets[stream->count] == size);
}

static uint32_t length(unsigned i) { return offsets[i + 1] - offsets[i]; }

static ooa_dts_reader* create(uint32_t mode) {
    ooa_dts_config c = config;
    c.input_mode = mode;
    ooa_dts_reader* reader = NULL;
    CHECK(api.dts_create(&c, &reader) == OOA_OK && reader);
    return reader;
}

static ooa_dts_reader* snapshot(const ooa_dts_reader* reader) {
    ooa_dts_reader* copy = NULL;
    CHECK(api.dts_clone(reader, config.epoch + 1, &copy) == OOA_OK && copy);
    return copy;
}

static ooa_frame* packet(ooa_dts_reader* reader, unsigned i) {
    ooa_frame* frame = NULL;
    uint32_t used;
    CHECK(api.dts_push(reader, data + offsets[i], length(i), &used, &frame) == OOA_OK);
    CHECK(frame && used == length(i));
    return frame;
}

static void verify(ooa_frame* frame, const Sequence* stream, unsigned i, unsigned cut, uint64_t epoch) {
    const unsigned channels = stream->channels, samples = stream->samples;
    const uint32_t pair[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT};
    const uint32_t surround[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                 OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT};
    const uint32_t wide[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                             OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT};
    const uint32_t* roles = channels == 8 ? wide : channels == 6 ? surround : pair;
    const unsigned coded51[] = {1, 2, 0, 5, 3, 4}, coded71[] = {1, 2, 0, 3, 6, 7, 4, 5};
    const unsigned replacement51[] = {0, 1, i == 2 || i == 3 ? 6u : 2u, 5, 3, 4};
    const int alternate = stream == &versions || stream == &dual;
    const int folded = alternate || stream == &parallel;
    const int muted = stream->flags[i] == OOA_DTS_HD_XLL_MUTED;
    const int fade = stream->flags[i] == OOA_DTS_HD_XLL_FADE_IN;
    ooa_frame_info info = INIT(ooa_frame_info);
    ooa_dts_info dts = INIT(ooa_dts_info);
    CHECK(api.frame_info(frame, &info) == OOA_OK && api.dts_frame_info(frame, &dts) == OOA_OK);
    CHECK(info.epoch == epoch && info.access_unit == i - cut && info.sequence == i - cut);
    CHECK(info.start_sample == config.start_sample + (int64_t)(i - cut) * samples);
    CHECK(info.sample_rate == samples * 48000 / 512 && info.sample_count == samples && !info.delay_samples);
    CHECK(info.source_known && info.source_byte_offset == config.source_byte_offset + offsets[i] - offsets[cut]);
    CHECK(dts.access_unit_bytes == length(i) && dts.profile == OOA_DTS_HD_MA && !dts.compatibility_fallback);
    CHECK(dts.hd_au_flags == stream->flags[i]);
    CHECK(info.scene_bound && info.base_decoded == !muted && info.intent == OOA_BASE_AUDIO);
    CHECK(info.signal_count == channels && info.element_count == 1 && !info.update_count);
    ooa_element_view bed = INIT(ooa_element_view);
    CHECK(api.frame_element(frame, 0, &bed) == OOA_OK && bed.kind == OOA_DIRECT_SPEAKERS);
    CHECK(bed.signal_count == channels && bed.speakers.count == channels && bed.signal_ids && bed.speakers.data);
    for (unsigned ch = 0; ch < channels; ++ch) {
        const ooa_speaker* speaker = (const void*)((const uint8_t*)bed.speakers.data + ch * bed.speakers.stride);
        ooa_signal_view plane = INIT(ooa_signal_view);
        CHECK(api.frame_signal(frame, ch, &plane) == OOA_OK && plane.samples && plane.sample_count == samples);
        CHECK(speaker->role == roles[ch] && bed.signal_ids[ch] == plane.signal_id);
        const unsigned coded = alternate ? replacement51[ch] :
                               channels == 8 ? coded71[ch] : channels == 6 ? coded51[ch] : ch;
        for (unsigned n = 0; n < samples; ++n) {
            const double actual = plane.samples[n * plane.sample_stride] * 8388608.0;
            int magnitude = (int)((coded + 1) * 1301 + n + (folded ? 1000 : 10000) * i);
            if (folded) magnitude *= ch >= 3 ? 256 : ch == 2 ? 16 : 1;
            const int sample = n & (stream == &dual ? 2u : 1u) ? -magnitude : magnitude;
            if (fade && n && n + 1 < samples) {
                // Multiply in either float or double, allowing two float roundings.
                const double delta = actual - sample * (double)n / (samples - 1);
                CHECK(delta > -0.015625 && delta < 0.015625);
            } else {
                CHECK(actual == (muted || (fade && !n) ? 0 : sample));
            }
        }
    }
    api.frame_release(frame);
}

static void finish(ooa_dts_reader* reader, ooa_status expected) {
    ooa_frame* out = NULL;
    CHECK(api.dts_finish(reader, &out) == expected && !out);
    api.dts_destroy(reader);
}

static void packets(const Sequence* stream) {
    ooa_dts_reader* reader = create(OOA_ACCESS_UNIT);
    for (unsigned i = 0; i < stream->count; ++i) {
        verify(packet(reader, i), stream, i, 0, config.epoch);
        // A snapshot retains any real output already delivered in this epoch.
        if (stream == &delayed && i == 0) finish(snapshot(reader), OOA_TRUNCATED);
        if (stream == &switched && i == 4) finish(snapshot(reader), OOA_END);
    }
    finish(reader, OOA_END);
}

static void byte_stream(const Sequence* stream, unsigned cut) {
    const unsigned count = stream->count;
    ooa_dts_reader* reader = create(OOA_BYTE_STREAM);
    for (unsigned i = 0; i < cut; ++i)
        CHECK(api.dts_preroll(reader, data + offsets[i], length(i)) == OOA_OK);
    // Clone with both a pending lossless frame and a partial ExSS header.
    uint32_t pos = offsets[cut], used;
    ooa_frame* frame = NULL;
    CHECK(api.dts_push(reader, data + pos, 7, &used, &frame) == OOA_NEED_INPUT && used == 7 && !frame);
    pos += used;
    ooa_dts_reader* copy = snapshot(reader);
    CHECK(api.dts_reset(reader, config.epoch + 2, config.start_sample, config.source_byte_offset) == OOA_OK);
    // Start a fresh sequence on the original while the copy retains the
    // split header, delayed bytes and any pending transition.
    CHECK(api.dts_push(reader, data, offsets[count], &used, &frame) == OOA_OK && frame);
    verify(frame, stream, 0, 0, config.epoch + 2);
    api.dts_destroy(reader);
    for (unsigned i = cut; i < count; ++i) {
        ooa_status status;
        do {
            if (pos == offsets[count]) {
                status = api.dts_finish(copy, &frame);
                break;
            }
            const uint32_t n = offsets[count] - pos < 137 ? offsets[count] - pos : 137;
            status = api.dts_push(copy, data + pos, n, &used, &frame);
            CHECK(used <= n && (status == OOA_OK || (status == OOA_NEED_INPUT && used == n && !frame)));
            pos += used;
        } while (status == OOA_NEED_INPUT);
        CHECK(status == OOA_OK && frame);
        verify(frame, stream, i, cut, config.epoch + 1);
    }
    CHECK(pos == offsets[count]);
    finish(copy, OOA_END);
}

static void reset_after_failure(const char* dir) {
    ooa_dts_reader* reader = create(OOA_ACCESS_UNIT);
    // A well-framed ExSS with only eight bytes of an immediately due XLL frame.
    const uint32_t n = load(dir, "xll-short.dts");
    uint32_t count;
    ooa_frame* out = NULL;
    CHECK(api.dts_push(reader, data, n, &count, &out) == OOA_TRUNCATED && count == n && !out);
    ooa_diagnostic d = INIT(ooa_diagnostic);
    CHECK(api.dts_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_FRAMING);
    CHECK(d.au_known && d.access_unit == 0 && d.byte_known && d.source_byte_offset == config.source_byte_offset);
    CHECK(api.dts_reset(reader, config.epoch, config.start_sample, config.source_byte_offset) == OOA_OK);
    const char* invalid[] = {"xll-residual.dts", "bed-only.dts"};
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t size = load(dir, invalid[i]);
        ooa_frame* frame = NULL;
        uint32_t used;
        CHECK(api.dts_push(reader, data, size, &used, &frame) == OOA_UNSUPPORTED && !frame && used == size);
        CHECK(api.dts_reset(reader, config.epoch + 2, config.start_sample, config.source_byte_offset) == OOA_OK);
    }
    index_packets(dir, &stereo);
    ooa_frame* held = packet(reader, 0);
    finish(reader, OOA_END);
    verify(held, &stereo, 0, 0, config.epoch + 2);
}

int main(int argc, char** argv) {
    CHECK(argc == 1 || argc == 2);
    CHECK(ooa_get_api(1, 25, sizeof(api), &api) == OOA_OK);
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_DTS_DECODE,
                                  .required_flags = OOA_DTS_NATIVE_XLL};
    ooa_capability_info cap = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &cap) == OOA_OK && cap.supported == (argc == 2));
    query.required_flags |= OOA_SCENE_CLONEABLE;
    CHECK(api.query_capability(&query, &cap) == OOA_OK && cap.supported == (argc == 2));
    ooa_dts_reader* reader = NULL;
    if (argc == 1) {
        CHECK(api.dts_create(&config, &reader) == OOA_UNSUPPORTED && !reader);
        return 0;
    }
    ooa_dts_config invalid = config;
    invalid.required_flags = OOA_DTS_NATIVE_XLL; // Capability queries only.
    CHECK(api.dts_create(&invalid, &reader) == OOA_UNSUPPORTED && !reader);
    reset_after_failure(argv[1]);
    index_packets(argv[1], &high);
    byte_stream(&high, 0);
    index_packets(argv[1], &parallel);
    packets(&parallel);
    byte_stream(&parallel, 1);
    index_packets(argv[1], &versions);
    packets(&versions);
    byte_stream(&versions, 1);
    index_packets(argv[1], &dual);
    packets(&dual);
    byte_stream(&dual, 1); // Snapshot includes part of the upper band.
    byte_stream(&dual, 2); // The first delivered frame selects centre B.
    index_packets(argv[1], &delayed);
    packets(&delayed);
    byte_stream(&delayed, 1);
    index_packets(argv[1], &switched);
    packets(&switched);
    byte_stream(&switched, 6); // The next real frame fades in, even after preroll.
    byte_stream(&switched, 7); // Preroll already consumed the fade.
    reader = create(OOA_ACCESS_UNIT);
    CHECK(api.dts_preroll(reader, data, length(0)) == OOA_OK);
    verify(packet(reader, 1), &switched, 1, 1, config.epoch);
    finish(reader, OOA_TRUNCATED);
    return 0;
}
