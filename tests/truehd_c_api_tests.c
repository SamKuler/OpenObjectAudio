// SPDX-License-Identifier: Apache-2.0
// C11 host. truehd_c_api.py supplies the fixtures in a private working directory.
#include <ooa/ooa.h>

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                                \
    do {                                                                                \
        if (!(condition)) {                                                             \
            fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
            exit(1);                                                                    \
        }                                                                               \
    } while (0)
#define INIT(type) {.struct_size = sizeof(type)}

static ooa_api_v1 api;
static const uint32_t surround[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                    OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT};
static const uint32_t immersive[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                                     OOA_SIDE_LEFT, OOA_SIDE_RIGHT, OOA_REAR_LEFT, OOA_REAR_RIGHT,
                                     OOA_TOP_FRONT_LEFT, OOA_TOP_FRONT_RIGHT, OOA_TOP_REAR_LEFT, OOA_TOP_REAR_RIGHT};

typedef struct {
    uint8_t data[8192];
    uint32_t size;
} bytes;

static bytes load(const char* name) {
    FILE* file = fopen(name, "rb");
    CHECK(file);
    bytes input;
    input.size = (uint32_t)fread(input.data, 1, sizeof(input.data), file);
    CHECK(input.size && feof(file) && fclose(file) == 0);
    return input;
}

static void save(const char* name, const float* samples, size_t count) {
    FILE* file = fopen(name, "wb");
    CHECK(file && fwrite(samples, sizeof(float), count, file) == count && fclose(file) == 0);
}

static unsigned supported(uint32_t feature, uint32_t required_flags) {
    ooa_capability_query query = INIT(ooa_capability_query);
    query.feature = feature;
    query.required_flags = required_flags;
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &info) == OOA_OK);
    return info.supported;
}

static ooa_truehd_config config(uint32_t presentation, uint32_t layout) {
    ooa_truehd_config c = INIT(ooa_truehd_config);
    c.epoch = 12;
    c.presentation = presentation;
    c.layout = layout;
    return c;
}

static ooa_truehd_reader* create(ooa_truehd_config c, ooa_status expected) {
    ooa_truehd_reader* reader = (ooa_truehd_reader*)1;
    CHECK(api.truehd_create(&c, &reader) == expected);
    CHECK((reader != NULL) == (expected == OOA_OK));
    return reader;
}

static void speakers(const ooa_truehd_block* b, const uint32_t* roles, unsigned count) {
    CHECK(b->channels == count && b->speaker_roles && !b->slots && !b->oamd && !b->oamd_bytes);
    CHECK(memcmp(b->speaker_roles, roles, count * sizeof(*roles)) == 0);
}

static void check_slots(const ooa_truehd_block* b) {
    const bytes payload = load("mixed.oamd");
    CHECK(!b->speaker_roles && b->slots && b->oamd && b->oamd_bytes == payload.size);
    CHECK(b->offset_known && b->sample_offset == 7 && !b->uninterpreted_extra);
    CHECK(memcmp(b->oamd, payload.data, payload.size) == 0);
    for (unsigned i = 0; i < 14; ++i) {
        const ooa_slot s = b->slots[i];
        if (i < 2) {
            CHECK(s.kind == OOA_OAMD_BED && s.bed_instance == 0);
            CHECK(s.bed_role == (i ? OOA_BED_LFE : OOA_BED_CENTRE));
        } else if (i < 12) {
            CHECK(s.kind == OOA_OAMD_ISF && s.isf_format == 2);
            CHECK(s.isf_ring == (i < 9 ? OOA_RING_MIDDLE : OOA_RING_UPPER));
            CHECK(s.isf_number == (i < 9 ? i - 1 : i - 8));
        } else {
            CHECK(s.kind == OOA_OAMD_DYNAMIC && s.dynamic_ordinal == i - 12);
        }
    }
}

static void presentations(void) {
    const bytes input = load("mixed.thd");
    const unsigned channels[] = {2, 6, 8, 14};
    for (unsigned p = OOA_TRUEHD_TWO; p <= OOA_TRUEHD_AUTO; ++p) {
        ooa_truehd_reader* reader = create(config(p, OOA_TRUEHD_SIGNALS), OOA_OK);
        ooa_truehd_block b = INIT(ooa_truehd_block);
        uint32_t used = 0;
        ooa_status status = api.truehd_push(reader, input.data, input.size, &used, &b);
        if (p == OOA_TRUEHD_AUTO) {
            CHECK(status == OOA_UNSUPPORTED);
        } else {
            CHECK(status == OOA_OK && used == input.size && b.presentation == p && b.layout == OOA_TRUEHD_SIGNALS);
            CHECK(b.channels == channels[p] && b.frames == 40 && b.substream_mask == (2u << p) - 1);
            if (p == OOA_TRUEHD_FOURTH) check_slots(&b);
            else speakers(&b, p == OOA_TRUEHD_EIGHT ? immersive : surround, channels[p]);
            for (unsigned j = 0; j < b.channels; ++j) {
                // The fourth presentation rotates the last coded column to slot zero.
                unsigned level = p == OOA_TRUEHD_FOURTH ? (j ? j : 14) : j + 1;
                for (unsigned i = 0; i < b.frames; ++i) CHECK(b.planes[j][i] == level / 8388608.0f);
            }
            CHECK(api.truehd_finish(reader, &b) == OOA_END);
        }
        api.truehd_destroy(reader);
    }
}

static void interleave(const ooa_truehd_block* b, float* out) {
    for (unsigned i = 0; i < b->frames; ++i)
        for (unsigned j = 0; j < b->channels; ++j)
            *out++ = b->planes[j][i];
}

static void mixed_render(unsigned isf) {
    const bytes input = load("mixed.thd");
    ooa_truehd_reader* reader = create(config(OOA_TRUEHD_FOURTH, OOA_7_1_4), OOA_OK);
    ooa_truehd_block b = INIT(ooa_truehd_block);
    uint32_t used;
    ooa_status status = api.truehd_push(reader, input.data, input.size, &used, &b);
    if (isf) {
        CHECK(status == OOA_OK && used == input.size && b.substream_mask == 15 && b.frames == 40);
        speakers(&b, immersive, 12);
        float pcm[40 * 12];
        interleave(&b, pcm);
        CHECK(pcm[22 * 12 + 3] == 0 && pcm[23 * 12 + 3] > 0);
        save("7.1.4.pcm", pcm, 40 * 12);
        CHECK(api.truehd_finish(reader, &b) == OOA_END);
    } else {
        CHECK(status == OOA_UNSUPPORTED);
    }
    api.truehd_destroy(reader);
}

enum { frames = 353, delay = 255 };
typedef struct {
    uint32_t pos, au_offset, count;
    float pcm[frames * 6]; // Also fits the 2-channel headphone delay and tail.
} timeline;

static void step(ooa_truehd_reader* reader, ooa_truehd_config c, const bytes* input, uint32_t chunk, timeline* t) {
    const uint32_t left = input->size - t->pos;
    if (chunk > left) chunk = left;
    ooa_truehd_block b = INIT(ooa_truehd_block);
    uint32_t used = 0;
    const ooa_status status = api.truehd_push(reader, input->data + t->pos, chunk, &used, &b);
    CHECK(used > 0 && used <= chunk);
    t->pos += used;
    if (status == OOA_NEED_INPUT) {
        CHECK(used == chunk);
        return;
    }
    CHECK(status == OOA_OK && b.epoch == c.epoch && b.source_byte_offset == t->au_offset);
    CHECK(b.output_sample == 65520 + t->count && b.sample_rate == 48000 && b.layout == c.layout);
    CHECK(b.presentation == OOA_TRUEHD_FOURTH && b.substream_mask == 8 && !b.filter_tail);
    CHECK(b.frames == (t->count == 320 ? 33u : 40u) && t->count + b.frames <= frames);
    CHECK(b.delay_samples == (c.layout == OOA_BINAURAL ? delay : 0));
    if (c.layout == OOA_TRUEHD_SIGNALS) {
        CHECK(b.channels == 3 && !b.speaker_roles && b.slots);
        CHECK(b.slots[0].kind == OOA_OAMD_BED && b.slots[0].bed_role == OOA_BED_LFE);
        CHECK(b.slots[1].kind == OOA_OAMD_DYNAMIC && b.slots[1].dynamic_ordinal == 0);
        CHECK(b.slots[2].kind == OOA_OAMD_DYNAMIC && b.slots[2].dynamic_ordinal == 1);
        if (t->count == 0 || t->count == 80) {
            CHECK(b.oamd && b.oamd_bytes && b.offset_known && b.sample_offset == 7);
        } else {
            CHECK(!b.oamd && !b.oamd_bytes && !b.offset_known);
        }
        for (unsigned i = 0; i < b.frames; ++i) {
            CHECK(b.planes[0][i] == 64 / 512.0f && b.planes[1][i] == -96 / 512.0f);
            CHECK(b.planes[2][i] == (32 + t->count / 40) / 512.0f);
        }
    } else if (c.layout == OOA_5_1) {
        speakers(&b, surround, 6);
    } else {
        CHECK(b.channels == 2 && !b.speaker_roles && !b.slots && !b.oamd_bytes);
    }
    interleave(&b, t->pcm + t->count * b.channels);
    t->count += b.frames;
    t->au_offset = t->pos;
}

static uint32_t complete(ooa_truehd_reader* reader, ooa_truehd_config c, const bytes* input,
                         uint32_t chunk, timeline* t) {
    while (t->pos < input->size) step(reader, c, input, chunk, t);
    CHECK(t->count == frames);
    uint32_t samples = frames * (c.layout == OOA_5_1 ? 6 : 3);
    ooa_truehd_block b = INIT(ooa_truehd_block);
    if (c.layout == OOA_BINAURAL) {
        b.struct_size = offsetof(ooa_truehd_block, planes);
        CHECK(api.truehd_finish(reader, &b) == OOA_ABI_MISMATCH);
        b.struct_size = sizeof(b);
        CHECK(api.truehd_finish(reader, &b) == OOA_OK);
        CHECK(b.filter_tail && !b.substream_mask && b.output_sample == 65520 + frames && b.epoch == c.epoch);
        // oar-direct has 256 taps. Drain includes the delayed programme end and the remaining filter response.
        CHECK(b.channels == 2 && b.layout == OOA_BINAURAL && b.frames == delay + 255 && b.delay_samples == delay);
        CHECK(!b.speaker_roles && !b.slots && !b.oamd_bytes);
        double energy = 0;
        for (unsigned i = delay; i < b.frames; ++i)
            for (unsigned j = 0; j < b.channels; ++j) energy += b.planes[j][i] * b.planes[j][i];
        CHECK(energy > 0);
        interleave(&b, t->pcm + frames * 2);
        samples = (frames + b.frames) * 2;
    }
    CHECK(api.truehd_finish(reader, &b) == OOA_END);
    return samples;
}

static void stream(uint32_t layout) {
    const bytes input = load("timeline.thd");
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, layout);
    char filters[] = "oar-direct";
    if (layout == OOA_BINAURAL) {
        c.binaural_filters = filters;
        c.required_flags = OOA_TRUEHD_CLONEABLE;
    }
    ooa_truehd_reader* reader = create(c, OOA_OK);
    filters[0] = '\0'; // The reader owns its filter selection across reset.
    ooa_truehd_block b = INIT(ooa_truehd_block);
    b.struct_size = offsetof(ooa_truehd_block, planes) + sizeof(b.planes) - 1;
    uint32_t used = UINT32_MAX;
    CHECK(api.truehd_push(reader, input.data, input.size, &used, &b) == OOA_ABI_MISMATCH && !used);
    b.struct_size = sizeof(b);

    // Save three bytes into AU 3 during the interrupted ramp. Abort the
    // original stream, then compare a fresh replay to the independent copy.
    timeline branch = {0};
    while (branch.count < 120) step(reader, c, &input, input.size, &branch);
    step(reader, c, &input, 3, &branch);
    CHECK(branch.pos == branch.au_offset + 3);
    ooa_truehd_reader* saved = NULL;
    CHECK(api.truehd_clone(reader, 13, &saved) == OOA_OK && saved);
    CHECK(api.truehd_finish(reader, &b) == OOA_TRUNCATED);
    ooa_diagnostic d = INIT(ooa_diagnostic);
    CHECK(api.truehd_diagnostic(reader, &d) == OOA_OK && d.status == OOA_TRUNCATED && d.epoch == c.epoch);
    CHECK(d.stage == OOA_STAGE_FRAMING && d.byte_known && d.source_byte_offset == branch.au_offset);
    CHECK(d.message && *d.message);
    used = UINT32_MAX;
    CHECK(api.truehd_push(reader, input.data, input.size, &used, &b) == OOA_TRUNCATED && !used);
    c.epoch = 14;
    CHECK(api.truehd_reset(reader, c.epoch) == OOA_OK);
    CHECK(api.truehd_diagnostic(reader, &d) == OOA_OK && d.status == OOA_OK);
    timeline replay = {0};
    const uint32_t samples = complete(reader, c, &input, 79, &replay);
    api.truehd_destroy(reader);
    c.epoch = 13;
    CHECK(complete(saved, c, &input, 1, &branch) == samples);
    CHECK(memcmp(replay.pcm, branch.pcm, samples * sizeof(float)) == 0);
    api.truehd_destroy(saved);
    if (layout == OOA_5_1) save("5.1.pcm", replay.pcm, frames * 6);
    if (layout == OOA_BINAURAL) save("binaural.pcm", replay.pcm + delay * 2, frames * 2);
}

static void compare_ears(const ooa_truehd_block* original, const ooa_truehd_block* copy, uint64_t epoch) {
    CHECK(copy->epoch == epoch && copy->output_sample == original->output_sample && copy->delay_samples == delay);
    CHECK(copy->filter_tail == original->filter_tail);
    if (!copy->filter_tail) CHECK(copy->source_byte_offset == original->source_byte_offset);
    CHECK(copy->frames == original->frames && copy->channels == 2 && original->channels == 2);
    for (unsigned ch = 0; ch < 2; ++ch)
        CHECK(memcmp(original->planes[ch], copy->planes[ch], copy->frames * sizeof(float)) == 0);
}

static void headphone_history(void) {
    // Fork at a 256-sample boundary, then restore again after the 8192-tap
    // history wraps. The last restore goes straight to drain with 136 frames
    // in the partial input block and 119 queued output frames per ear.
    FILE* file = fopen("history.thd", "rb");
    CHECK(file);
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_BINAURAL);
    c.required_flags = OOA_TRUEHD_CLONEABLE;
    c.binaural_filters = "oar-reverberant";
    ooa_truehd_reader* original = create(c, OOA_OK);
    ooa_truehd_reader* branch = NULL;
    ooa_truehd_block a = INIT(ooa_truehd_block), b = INIT(ooa_truehd_block);
    uint32_t count = 0;
    uint8_t data[4096];
    size_t size;
    while ((size = fread(data, 1, sizeof(data), file)) != 0) {
        for (uint32_t pos = 0; pos < size;) {
            uint32_t used;
            const ooa_status status = api.truehd_push(original, data + pos, (uint32_t)size - pos, &used, &a);
            CHECK((status == OOA_OK || status == OOA_NEED_INPUT) && used && used <= size - pos);
            if (branch) {
                uint32_t replayed;
                CHECK(api.truehd_push(branch, data + pos, used, &replayed, &b) == status && replayed == used);
                if (status == OOA_OK) compare_ears(&a, &b, 21);
            }
            pos += used;
            if (status == OOA_OK) {
                count += a.frames;
                if (count == 1280) CHECK(api.truehd_clone(original, 21, &branch) == OOA_OK && branch);
            }
        }
    }
    CHECK(feof(file) && fclose(file) == 0 && count == 8840);
    ooa_truehd_reader* last = NULL;
    CHECK(api.truehd_clone(branch, 22, &last) == OOA_OK && last);
    api.truehd_destroy(branch);
    CHECK(api.truehd_finish(original, &a) == OOA_OK && a.filter_tail && a.frames == delay + 8191);
    CHECK(api.truehd_finish(last, &b) == OOA_OK);
    compare_ears(&a, &b, 22);
    CHECK(api.truehd_finish(last, &b) == OOA_END);
    ooa_truehd_reader* ended = (ooa_truehd_reader*)1;
    CHECK(api.truehd_clone(last, 23, &ended) == OOA_INVALID_STATE && !ended);
    api.truehd_destroy(last);
    api.truehd_destroy(original);
}

static void offset_policy(const char* path, uint32_t capacity, ooa_status expected) {
    const bytes input = load(path);
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_5_1);
    c.assume_au_offset = 1;
    c.struct_size = capacity;
    ooa_truehd_reader* reader = create(c, OOA_OK);
    ooa_truehd_block b = INIT(ooa_truehd_block);
    b.struct_size = offsetof(ooa_truehd_block, planes) + sizeof(b.planes);
    b.speaker_roles = immersive;
    uint32_t used;
    CHECK(api.truehd_push(reader, input.data, input.size, &used, &b) == expected && used == input.size);
    if (expected == OOA_OK) {
        CHECK(b.written_size == b.struct_size && b.required_size == sizeof(b) && b.speaker_roles == immersive);
        CHECK(b.frames == 40 && b.planes[0][0] == -96 / 512.0f);
        CHECK(api.truehd_finish(reader, &b) == OOA_END);
    } else {
        ooa_diagnostic d = INIT(ooa_diagnostic);
        CHECK(api.truehd_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_BINDING);
    }
    api.truehd_destroy(reader);
}

static void native_rates(void) {
    CHECK(supported(OOA_CAP_TRUEHD_DECODE, OOA_TRUEHD_NATIVE_RATES));
    const bytes input = load("high.thd");
    ooa_truehd_config c = config(OOA_TRUEHD_SIX, OOA_TRUEHD_SIGNALS);
    ooa_truehd_block b = INIT(ooa_truehd_block);
    uint32_t used;
    ooa_truehd_reader* reader = create(c, OOA_OK);
    // Existing 1.7 hosts may only have room for 40 frames.
    CHECK(api.truehd_push(reader, input.data, input.size, &used, &b) == OOA_UNSUPPORTED);
    api.truehd_destroy(reader);
    c.required_flags = OOA_TRUEHD_NATIVE_RATES;
    reader = create(c, OOA_OK);
    CHECK(api.truehd_push(reader, input.data, input.size, &used, &b) == OOA_OK);
    CHECK(b.sample_rate == 192000 && b.frames == OOA_TRUEHD_MAX_AU_FRAMES && used < input.size);
    speakers(&b, surround, 6);
    CHECK(b.planes[0][159] == 459.0f / 8388608.0f);
    ooa_truehd_reader* copy = NULL;
    CHECK(api.truehd_clone(reader, 17, &copy) == OOA_OK);
    api.truehd_destroy(reader);
    const uint32_t next = used;
    CHECK(api.truehd_push(copy, input.data + next, input.size - next, &used, &b) == OOA_OK);
    CHECK(b.epoch == 17 && b.sample_rate == 192000 && b.output_sample == 160 && b.frames == 1);
    CHECK(b.planes[0][0] == 462.0f / 8388608.0f);
    CHECK(api.truehd_finish(copy, &b) == OOA_END);
    CHECK(api.truehd_reset(copy, 18) == OOA_OK);
    CHECK(api.truehd_push(copy, input.data, input.size, &used, &b) == OOA_OK);
    CHECK(b.epoch == 18 && b.sample_rate == 192000 && b.frames == 160);
    api.truehd_destroy(copy);
    c.required_flags = UINT32_MAX;
    create(c, OOA_UNSUPPORTED);
}

static void headphone_preroll(void) {
    const bytes input = load("aligned.thd");
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_BINAURAL);
    c.assume_au_offset = 1;
    ooa_truehd_reader* reader = create(c, OOA_OK);
    ooa_truehd_block b = INIT(ooa_truehd_block);
    uint32_t used;
    CHECK(api.truehd_push(reader, input.data, input.size, &used, &b) == OOA_OK);
    CHECK(b.frames == 40 && b.output_sample - b.delay_samples == -255);
    ooa_truehd_reader* unsupported = (ooa_truehd_reader*)1;
    CHECK(api.truehd_clone(reader, 13, &unsupported) == OOA_UNSUPPORTED && !unsupported);
    CHECK(api.truehd_finish(reader, &b) == OOA_OK && b.filter_tail);
    CHECK(b.output_sample - b.delay_samples == -215 && b.frames >= delay);
    CHECK(api.truehd_finish(reader, &b) == OOA_END);
    api.truehd_destroy(reader);
}

#if OOA_ABI_MINOR >= 106
typedef struct {
    float* pcm; /* Interleaved ears, including the delay and the filter tail. */
    size_t frames;
    int64_t first;
} ears;

static uint8_t* load_all(const char* name, size_t* size) {
    FILE* file = fopen(name, "rb");
    CHECK(file && fseek(file, 0, SEEK_END) == 0);
    const long length = ftell(file);
    CHECK(length > 0 && fseek(file, 0, SEEK_SET) == 0);
    uint8_t* data = malloc((size_t)length);
    CHECK(data && fread(data, 1, (size_t)length, file) == (size_t)length && fclose(file) == 0);
    *size = (size_t)length;
    return data;
}

static void append_ears(ears* out, const ooa_truehd_block* b) {
    CHECK(b->channels == 2 && b->delay_samples == delay);
    if (!out->frames) out->first = b->output_sample;
    CHECK(b->output_sample == out->first + (int64_t)out->frames);
    out->pcm = realloc(out->pcm, (out->frames + b->frames) * 2 * sizeof(float));
    CHECK(out->pcm);
    for (uint32_t i = 0; i < b->frames; ++i)
        for (unsigned ch = 0; ch < 2; ++ch) out->pcm[2 * (out->frames + i) + ch] = b->planes[ch][i];
    out->frames += b->frames;
}

/* Push the remaining input and drain. Clone once the output reaches fork. */
static ears drive(ooa_truehd_reader* reader, const uint8_t* data, size_t size, size_t fork, ooa_truehd_reader** copy,
                  size_t* resume) {
    ears out = {0};
    ooa_truehd_block b = INIT(ooa_truehd_block);
    for (size_t pos = 0; pos < size;) {
        uint32_t used;
        const uint32_t n = (uint32_t)(size - pos < 4096 ? size - pos : 4096);
        const ooa_status status = api.truehd_push(reader, data + pos, n, &used, &b);
        CHECK(status == OOA_OK || status == OOA_NEED_INPUT);
        pos += used;
        if (status == OOA_OK) {
            append_ears(&out, &b);
            if (copy && !*copy && out.frames >= fork) {
                CHECK(api.truehd_clone(reader, 31, copy) == OOA_OK && *copy);
                *resume = pos;
            }
        }
    }
    for (ooa_status status; (status = api.truehd_finish(reader, &b)) != OOA_END;) {
        CHECK(status == OOA_OK && b.filter_tail);
        append_ears(&out, &b);
    }
    return out;
}

static ooa_head_pose yaw(int64_t sample, double angle) {
    ooa_head_pose p = INIT(ooa_head_pose);
    p.sample = sample;
    p.w = cos(angle / 2);
    p.z = sin(angle / 2);
    return p;
}

static void headphone_motion(void) {
    size_t size;
    uint8_t* data = load_all("history.thd", &size);
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_BINAURAL);
    c.binaural_filters = "oar-direct";
    /* The restart clock of the first AU, from a separate fixed-head reader. */
    ooa_truehd_reader* fixed = create(c, OOA_OK);
    const ears reference = drive(fixed, data, size, 0, NULL, NULL);
    api.truehd_destroy(fixed);
    const int64_t origin = reference.first;

    /* Keyframes every 1001 samples on the bed clock, turning up to 80 degrees. */
    c.required_flags = OOA_TRUEHD_CLONE_HEAD_POSES;
    ooa_truehd_reader* moving = create(c, OOA_OK);
    ooa_head_pose bad = yaw(origin, 0.3);
    bad.reserved = 1;
    CHECK(api.truehd_add_head_pose(moving, &bad) == OOA_INVALID_ARGUMENT);
    bad = yaw(origin, 0.3);
    bad.w = 2;
    CHECK(api.truehd_add_head_pose(moving, &bad) == OOA_INVALID_ARGUMENT);
    CHECK(api.truehd_add_head_pose(moving, NULL) == OOA_INVALID_ARGUMENT);
    CHECK(api.truehd_add_head_pose(NULL, &bad) == OOA_INVALID_ARGUMENT);
    for (int i = 0; i <= 9; ++i) {
        const ooa_head_pose p = yaw(origin + 1001 * i, 1.4 * sin(i * 0.8));
        CHECK(api.truehd_add_head_pose(moving, &p) == OOA_OK);
    }
    const ooa_head_pose early = yaw(origin + 1000, 0);
    CHECK(api.truehd_add_head_pose(moving, &early) == OOA_INVALID_ARGUMENT);
    ooa_truehd_reader* branch = NULL;
    size_t resume = 0;
    const ears turned = drive(moving, data, size, 3000, &branch, &resume);
    CHECK(turned.first == origin && turned.frames == reference.frames);
    CHECK(memcmp(turned.pcm, reference.pcm, 2 * delay * sizeof(float)) == 0);
    double moved = 0;
    for (size_t i = 0; i < 2 * turned.frames; ++i) {
        const double d = turned.pcm[i] - reference.pcm[i];
        moved = d * d > moved ? d * d : moved;
    }
    CHECK(moved > 1e-8);
    /* A snapshot after several keyframes continues the same rotations. */
    CHECK(branch && resume < size);
    const ears tail = drive(branch, data + resume, size - resume, 0, NULL, NULL);
    CHECK(tail.first >= origin && tail.first + (int64_t)tail.frames == origin + (int64_t)turned.frames);
    const size_t skip = (size_t)(tail.first - origin);
    CHECK(memcmp(tail.pcm, turned.pcm + 2 * skip, tail.frames * 2 * sizeof(float)) == 0);
    ooa_head_pose late = yaw(origin + 99999, 0);
    CHECK(api.truehd_add_head_pose(branch, &late) == OOA_INVALID_STATE);
    api.truehd_destroy(branch);

    /* Reset discards the poses: the stream renders as with a fixed head. */
    CHECK(api.truehd_reset(moving, 32) == OOA_OK);
    const ears again = drive(moving, data, size, 0, NULL, NULL);
    CHECK(again.frames == reference.frames && memcmp(again.pcm, reference.pcm, again.frames * 2 * sizeof(float)) == 0);
    api.truehd_destroy(moving);

    /* Identity keyframes leave the fixed-head output unchanged. */
    ooa_truehd_reader* still = create(c, OOA_OK);
    for (int i = 0; i < 3; ++i) {
        const ooa_head_pose p = yaw(origin + 4000 * i, 0);
        CHECK(api.truehd_add_head_pose(still, &p) == OOA_OK);
    }
    const ears level = drive(still, data, size, 0, NULL, NULL);
    CHECK(level.frames == reference.frames && memcmp(level.pcm, reference.pcm, level.frames * 2 * sizeof(float)) == 0);
    api.truehd_destroy(still);

    /* Without the new flag a reader with poses keeps the old clone refusal. */
    c.required_flags = OOA_TRUEHD_CLONEABLE;
    ooa_truehd_reader* plain = create(c, OOA_OK);
    ooa_truehd_reader* refused = (ooa_truehd_reader*)1;
    CHECK(api.truehd_clone(plain, 33, &refused) == OOA_OK && refused);
    api.truehd_destroy(refused);
    const ooa_head_pose p = yaw(origin, 0.5);
    CHECK(api.truehd_add_head_pose(plain, &p) == OOA_OK);
    refused = (ooa_truehd_reader*)1;
    CHECK(api.truehd_clone(plain, 34, &refused) == OOA_UNSUPPORTED && !refused);
    api.truehd_destroy(plain);

    /* Only binaural readers turn with the head. */
    c.required_flags = OOA_TRUEHD_CLONE_HEAD_POSES;
    c.layout = OOA_7_1_4;
    c.binaural_filters = NULL;
    create(c, OOA_INVALID_ARGUMENT);
    c.required_flags = 0;
    ooa_truehd_reader* speakers = create(c, OOA_OK);
    CHECK(api.truehd_add_head_pose(speakers, &p) == OOA_UNSUPPORTED);
    api.truehd_destroy(speakers);
    ooa_truehd_reader* signals = create(config(OOA_TRUEHD_FOURTH, OOA_TRUEHD_SIGNALS), OOA_OK);
    CHECK(api.truehd_add_head_pose(signals, &p) == OOA_UNSUPPORTED);
    api.truehd_destroy(signals);
    free(reference.pcm);
    free(turned.pcm);
    free(tail.pcm);
    free(again.pcm);
    free(level.pcm);
    free(data);
}
#endif

int main(void) {
    CHECK(ooa_get_api(1, 7, sizeof(api), &api) == OOA_OK && api.written_size >= sizeof(api));
    CHECK(api.truehd_create && api.truehd_destroy && api.truehd_push && api.truehd_finish &&
          api.truehd_reset && api.truehd_clone && api.truehd_diagnostic);
    CHECK(supported(OOA_CAP_TRUEHD_DECODE, 0));
    native_rates();
    const unsigned render = supported(OOA_CAP_TRUEHD_RENDER, 0);
    const unsigned isf = supported(OOA_CAP_TRUEHD_ISF, 0);
    const unsigned ears = supported(OOA_CAP_TRUEHD_BINAURAL, 0);
    CHECK(!isf || render);
    CHECK(ears == (render && supported(OOA_CAP_SCENE_BINAURAL, 0)));
    CHECK(supported(OOA_CAP_TRUEHD_BINAURAL, OOA_TRUEHD_CLONEABLE) == ears);
    ooa_capability_query q = INIT(ooa_capability_query);
    q.feature = OOA_CAP_TRUEHD_RENDER;
    q.native_profile_known = 1;
    q.native_profile = OOA_NATIVE_RENDER_OOA_ROOM_V1;
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == render);
    CHECK(info.native_render_profile_known && info.native_render_profile == q.native_profile);
    q.native_profile = UINT32_MAX;
    CHECK(api.query_capability(&q, &info) == OOA_OK && !info.supported);
    create(config(OOA_TRUEHD_EIGHT, OOA_5_1), OOA_INVALID_ARGUMENT);
    presentations();
    stream(OOA_TRUEHD_SIGNALS);
    if (render) {
        stream(OOA_5_1);
        mixed_render(isf);
        // A shorter host configuration omits the opt-in and keeps strict timing.
        offset_policy("untimed.thd", offsetof(ooa_truehd_config, assume_au_offset), OOA_BINDING_UNRESOLVED);
        offset_policy("untimed.thd", sizeof(ooa_truehd_config), OOA_OK);
        offset_policy("aligned.thd", sizeof(ooa_truehd_config), OOA_OK);
        offset_policy("unaligned.thd", sizeof(ooa_truehd_config), OOA_BINDING_UNRESOLVED);
    } else {
        create(config(OOA_TRUEHD_FOURTH, OOA_5_1), OOA_UNSUPPORTED);
    }
    if (ears) {
        stream(OOA_BINAURAL);
        headphone_preroll();
        headphone_history();
    } else create(config(OOA_TRUEHD_FOURTH, OOA_BINAURAL), OOA_UNSUPPORTED);
#if OOA_ABI_MINOR >= 106
    /* ABI 1.106 hosts on older libraries see neither the entry nor the flag. */
    const unsigned motion = api.abi_minor >= 106 &&
        api.written_size >= offsetof(ooa_api_v1, truehd_add_head_pose) + sizeof(api.truehd_add_head_pose) &&
        api.truehd_add_head_pose;
    if (motion) CHECK(supported(OOA_CAP_TRUEHD_BINAURAL, OOA_TRUEHD_CLONE_HEAD_POSES) == ears);
    if (motion && ears) headphone_motion();
#endif
    return 0;
}
