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

#if OOA_ABI_MINOR >= 114
static void source_clock(const ooa_truehd_block* b, uint32_t rate, uint32_t samples, int64_t first) {
    if (api.abi_minor >= 114) {
        CHECK(b->source_sample_rate == rate && b->source_frames == samples && b->source_sample == first);
    }
}
#else
#define source_clock(...) ((void)0)
#endif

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
        // Fourth presentation: move the final coded column to slot 0.
        const unsigned level = i ? i : 14;
        for (unsigned j = 0; j < b->frames; ++j) CHECK(b->planes[i][j] == level / 8388608.0f);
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
            source_clock(&b, 48000, 40, 0);
            if (p == OOA_TRUEHD_FOURTH) check_slots(&b);
            else {
                speakers(&b, p == OOA_TRUEHD_EIGHT ? immersive : surround, channels[p]);
                for (unsigned j = 0; j < b.channels; ++j)
                    for (unsigned i = 0; i < b.frames; ++i) CHECK(b.planes[j][i] == (j+1) / 8388608.0f);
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
    uint32_t rate, length; // Source clock and programme length.
    uint32_t pos, au_offset, count; // Input offsets in bytes, output count in frames.
    float pcm[frames * 6]; // Also fits the 2-channel headphone delay and tail.
} timeline;

static unsigned source_step(ooa_truehd_config c, const timeline* t) {
    return c.layout == OOA_BINAURAL ? t->rate / 48000 : 1;
}

static unsigned headphone_delay(const timeline* t) {
    return delay + (t->rate == 96000 ? 40 : 0);
}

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
    const unsigned ratio = source_step(c, t);
    CHECK(b.output_sample == 65520 / ratio + t->count && b.sample_rate == t->rate / ratio && b.layout == c.layout);
    CHECK(b.presentation == OOA_TRUEHD_FOURTH && b.substream_mask == 8 && !b.filter_tail);
    const uint32_t au = t->rate / 1200, start = t->count * ratio;
    CHECK(start < t->length);
    const uint32_t source = t->length - start < au ? t->length - start : au;
    source_clock(&b, t->rate, source, 65520 + start);
    CHECK(b.frames == (source + ratio - 1) / ratio);
    CHECK(b.delay_samples == (c.layout == OOA_BINAURAL ? headphone_delay(t) : 0));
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
    const unsigned ratio = source_step(c, t);
    CHECK(t->count == (t->length + ratio - 1) / ratio);
    uint32_t samples = t->count * (c.layout == OOA_5_1 ? 6 : 3);
    ooa_truehd_block b = INIT(ooa_truehd_block);
    if (c.layout == OOA_BINAURAL) {
        b.struct_size = offsetof(ooa_truehd_block, planes);
        CHECK(api.truehd_finish(reader, &b) == OOA_ABI_MISMATCH);
        b.struct_size = sizeof(b);
        CHECK(api.truehd_finish(reader, &b) == OOA_OK);
        const unsigned latency = headphone_delay(t);
        CHECK(b.filter_tail && !b.substream_mask && !b.source_byte_offset && b.epoch == c.epoch);
        CHECK(b.sample_rate == 48000 && b.output_sample == 65520 / ratio + t->count);
        source_clock(&b, 0, 0, 0);
        // oar-direct has 256 taps. Drain includes the delayed programme end and the remaining filter response.
        CHECK(b.channels == 2 && b.layout == OOA_BINAURAL && b.frames == latency + 255 && b.delay_samples == latency);
        CHECK(!b.speaker_roles && !b.slots && !b.oamd_bytes);
        double energy = 0;
        for (unsigned i = latency; i < b.frames; ++i)
            for (unsigned j = 0; j < b.channels; ++j) energy += b.planes[j][i] * b.planes[j][i];
        CHECK(energy > 0);
        interleave(&b, t->pcm + t->count * 2);
        samples = (t->count + b.frames) * 2;
        for (unsigned i = 0; i < latency * 2; ++i) CHECK(t->pcm[i] == 0);
    }
    CHECK(api.truehd_finish(reader, &b) == OOA_END);
    return samples;
}

static void stream(ooa_truehd_config c, uint32_t rate, const char* path, const char* output) {
    const bytes input = load(path);
    char filters[] = "oar-direct";
    if (c.layout == OOA_BINAURAL) {
        c.binaural_filters = filters;
        c.required_flags |= OOA_TRUEHD_CLONEABLE;
    }
    ooa_truehd_reader* reader = create(c, OOA_OK);
    filters[0] = '\0'; // The reader owns its filter selection across reset.
    ooa_truehd_block b = INIT(ooa_truehd_block);
    b.struct_size = offsetof(ooa_truehd_block, planes) + sizeof(b.planes) - 1;
    uint32_t used = UINT32_MAX;
    CHECK(api.truehd_push(reader, input.data, input.size, &used, &b) == OOA_ABI_MISMATCH && !used);
    b.struct_size = sizeof(b);

    // Save the next AU prefix during playback. Abort the original stream,
    // then compare a fresh replay to the independent copy.
    timeline branch = {.rate = rate, .length = rate == 96000 ? 177u : frames};
    while (branch.count * source_step(c, &branch) < 120) step(reader, c, &input, input.size, &branch);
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
    if (rate == 96000) {
        // Switch the source clock twice. The clone retains its pending
        // packet prefix, gain history and unwrapped 96 kHz sample clock.
        const bytes standard = load("timeline.thd");
        CHECK(api.truehd_reset(reader, c.epoch) == OOA_OK);
        timeline other = {.rate = 48000, .length = frames};
        if (c.layout == OOA_BINAURAL) {
            const uint32_t n = complete(reader, c, &standard, standard.size, &other);
            ooa_truehd_config plain = c;
            plain.required_flags = 0;
            plain.binaural_filters = "oar-direct";
            ooa_truehd_reader* fixed = create(plain, OOA_OK);
            timeline original = {.rate = 48000, .length = frames};
            CHECK(complete(fixed, plain, &standard, standard.size, &original) == n);
            CHECK(memcmp(other.pcm, original.pcm, n * sizeof(float)) == 0);
            api.truehd_destroy(fixed);
        } else {
            while (other.count < 80) step(reader, c, &standard, standard.size, &other);
            // At 48 kHz either Evolution clock reaches the first step at sample 55.
            CHECK(other.pcm[54*6] == 0 && fabs(other.pcm[55*6] + 96.0 / (512 * 65)) < 4e-8);
        }
        ++c.epoch;
    }
    CHECK(api.truehd_reset(reader, c.epoch) == OOA_OK);
    CHECK(api.truehd_diagnostic(reader, &d) == OOA_OK && d.status == OOA_OK);
    timeline replay = {.rate = rate, .length = branch.length};
    const uint32_t samples = complete(reader, c, &input, 79, &replay);
    api.truehd_destroy(reader);
    c.epoch = 13;
    CHECK(complete(saved, c, &input, 1, &branch) == samples);
    CHECK(memcmp(replay.pcm, branch.pcm, samples * sizeof(float)) == 0);
    api.truehd_destroy(saved);
    if (c.layout == OOA_5_1) save(output, replay.pcm, replay.length * 6);
    if (c.layout == OOA_BINAURAL && output)
        save(output, replay.pcm + headphone_delay(&replay) * 2, replay.count * 2);
}

#if OOA_ABI_MINOR >= 107
/* timeline.thd has two dynamic points at +45 and -45 degrees and an
   independent LFE. Use a horizontal ring offset from both directions. */
static void polar_timeline(uint32_t count) {
    const bytes input = load("timeline.thd");
    ooa_speaker layout[64];
    uint32_t roles[64];
    double gains[2][64] = {{0}};
    for (uint32_t ch = 0; ch < count; ++ch) {
        const uint32_t role = ch == 62 ? OOA_LFE : ch == 63 ? OOA_REAR_LEFT : OOA_CUSTOM;
        roles[ch] = role;
        layout[ch] = (ooa_speaker){sizeof(ooa_speaker), role, role == OOA_CUSTOM ? ch + 1 : 0,
                                   role != OOA_LFE, 5.0 * ch - 158, 0, 1};
    }
    for (unsigned point = 0; point < 2; ++point) {
        double energy = 0;
        for (uint32_t ch = 0; ch < count; ++ch) {
            if (roles[ch] == OOA_LFE) continue;
            const double angle = (layout[ch].azimuth - (point ? -45 : 45)) * acos(-1) / 180;
            const double weight = 1 / (1 - cos(angle));
            gains[point][ch] = weight;
            energy += weight * weight;
        }
        for (uint32_t ch = 0; ch < count; ++ch) gains[point][ch] /= sqrt(energy);
    }
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_TRUEHD_CUSTOM);
    c.native_profile_known = 1;
    c.native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1;
    c.speakers = (ooa_array){layout, count, sizeof(*layout)};
    ooa_truehd_reader* reader = create(c, OOA_OK);
    memset(layout, 0, sizeof(layout)); /* The caller can release the array after create. */
    ooa_head_pose pose = INIT(ooa_head_pose);
    pose.w = 1;
    CHECK(api.truehd_add_head_pose(reader, &pose) == OOA_UNSUPPORTED);
    ooa_truehd_block b = INIT(ooa_truehd_block);
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass) CHECK(api.truehd_reset(reader, ++c.epoch) == OOA_OK);
        uint32_t total = 0;
        for (uint32_t pos = 0; pos < input.size;) {
            uint32_t used;
            CHECK(api.truehd_push(reader, input.data + pos, input.size - pos, &used, &b) == OOA_OK);
            CHECK(used && used <= input.size - pos && b.source_byte_offset == pos);
            pos += used;
            CHECK(b.epoch == c.epoch && b.layout == OOA_TRUEHD_CUSTOM && b.presentation == OOA_TRUEHD_FOURTH);
            CHECK(b.output_sample == 65520 + total && !b.delay_samples && b.frames == (total == 320 ? 33u : 40u));
            speakers(&b, roles, count);
            for (uint32_t i = 0; i < b.frames; ++i) {
                const double sample = total + i;
                const double in = fmin(65, fmax(0, sample - 86)) / 65;
                const double out = fmin(32, fmax(0, sample - 54)) / 65 * (1 - in);
                for (uint32_t ch = 0; ch < count; ++ch) {
                    const double expected = roles[ch] == OOA_LFE ? 64 * out :
                        -96 * out * gains[0][ch] + (32 + total / 40) * in * gains[1][ch];
                    CHECK(fabs(b.planes[ch][i] - expected / 512) < 4e-8);
                }
            }
            total += b.frames;
            if (!pass && total == 120) {
                ooa_truehd_reader* copy = NULL;
                CHECK(api.truehd_clone(reader, ++c.epoch, &copy) == OOA_OK && copy);
                api.truehd_destroy(reader);
                reader = copy;
            }
        }
        CHECK(total == frames && api.truehd_finish(reader, &b) == OOA_END);
    }
    api.truehd_destroy(reader);
}

static void polar_config(unsigned render) {
    ooa_speaker layout[65];
    for (unsigned i = 0; i < 65; ++i)
        layout[i] = (ooa_speaker){sizeof(ooa_speaker), OOA_CUSTOM, i + 1, 1, (double)i, 0, 1};
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_TRUEHD_CUSTOM);
    c.speakers = (ooa_array){layout, 1, sizeof(*layout)};
    c.native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1;
    create(c, OOA_UNSUPPORTED); /* Missing explicit selection. */
    c.native_profile_known = 1;
    c.native_profile = OOA_NATIVE_RENDER_OOA_ROOM_V1;
    create(c, OOA_UNSUPPORTED);
    c.native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1;
    c.struct_size = offsetof(ooa_truehd_config, speakers) + sizeof(c.speakers) - 1;
    create(c, OOA_ABI_MISMATCH);
    c.struct_size = sizeof(c);
    if (!render) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    c.speakers.count = 65;
    create(c, OOA_INVALID_ARGUMENT);
    c.speakers.count = 0;
    create(c, OOA_INVALID_ARGUMENT);
    c.speakers.count = 2;
    layout[1].custom_id = layout[0].custom_id;
    create(c, OOA_INVALID_ARGUMENT); /* Duplicate identity. */
    c.speakers.count = 1;
    layout[0].struct_size = offsetof(ooa_speaker, distance);
    create(c, OOA_ABI_MISMATCH);
    layout[0] = (ooa_speaker){.struct_size = sizeof(*layout), .role = OOA_LFE};
    create(c, OOA_INVALID_ARGUMENT); /* No full-band output. */
    c.native_profile_known = 0;
    c.layout = OOA_TRUEHD_SIGNALS;
    create(c, OOA_INVALID_ARGUMENT);
    c.layout = OOA_5_1;
    create(c, OOA_INVALID_ARGUMENT);
    /* An old prefix ignores the trailing nonempty array. */
    c.struct_size = offsetof(ooa_truehd_config, speakers);
    api.truehd_destroy(create(c, OOA_OK));
    polar_timeline(1);
    polar_timeline(17);
    polar_timeline(64);
}
#endif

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

static void offset_policy(const char* path, uint32_t capacity, uint32_t rate_flag, ooa_status expected) {
    const bytes input = load(path);
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_5_1);
    c.assume_au_offset = 1;
    c.required_flags = rate_flag;
    c.struct_size = capacity;
    ooa_truehd_reader* reader = create(c, OOA_OK);
    ooa_truehd_block b = INIT(ooa_truehd_block);
    b.struct_size = offsetof(ooa_truehd_block, planes) + sizeof(b.planes);
    b.speaker_roles = immersive;
    uint32_t used;
    CHECK(api.truehd_push(reader, input.data, input.size, &used, &b) == expected && used == input.size);
    if (expected == OOA_OK) {
        CHECK(b.written_size == b.struct_size && b.speaker_roles == immersive);
#if OOA_ABI_MINOR >= 114
        CHECK(b.required_size == (api.abi_minor >= 114 ? sizeof(b) : offsetof(ooa_truehd_block, source_sample_rate)));
#else
        CHECK(b.required_size >= sizeof(b));
#endif
        CHECK(b.frames == (rate_flag ? 80u : 40u) && b.planes[0][0] == -96 / 512.0f);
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
    source_clock(&b, 192000, 160, 0);
    CHECK(b.planes[0][159] == 459.0f / 8388608.0f);
    ooa_truehd_reader* copy = NULL;
    CHECK(api.truehd_clone(reader, 17, &copy) == OOA_OK);
    api.truehd_destroy(reader);
    const uint32_t next = used;
    CHECK(api.truehd_push(copy, input.data + next, input.size - next, &used, &b) == OOA_OK);
    CHECK(b.epoch == 17 && b.sample_rate == 192000 && b.output_sample == 160 && b.frames == 1);
    source_clock(&b, 192000, 1, 160);
    CHECK(b.planes[0][0] == 462.0f / 8388608.0f);
    CHECK(api.truehd_finish(copy, &b) == OOA_END);
    CHECK(api.truehd_reset(copy, 18) == OOA_OK);
    CHECK(api.truehd_push(copy, input.data, input.size, &used, &b) == OOA_OK);
    CHECK(b.epoch == 18 && b.sample_rate == 192000 && b.frames == 160);
    api.truehd_destroy(copy);
    c.required_flags = UINT32_MAX;
    create(c, OOA_UNSUPPORTED);
}

#if OOA_ABI_MINOR >= 110
static uint32_t unit_size(const uint8_t* data) {
    return 2u * (((data[0] & 15u) << 8) | data[1]);
}

static uint32_t fourth96_unit(ooa_truehd_reader* reader, const bytes* input, uint32_t pos,
                              uint32_t buffered, unsigned au, uint64_t epoch) {
    /* FBA length is in words. A cloned reader already owns the partial prefix. */
    const uint8_t* data = input->data + pos;
    const uint32_t size = unit_size(data);
    ooa_truehd_block b = INIT(ooa_truehd_block);
    uint32_t used;
    CHECK(api.truehd_push(reader, data + buffered, input->size - pos - buffered, &used, &b) == OOA_OK);
    CHECK(used + buffered == size && b.source_byte_offset == pos && b.epoch == epoch);
    CHECK(b.sample_rate == 96000 && b.output_sample == 65520 + 80*au && b.frames == (au < 2 ? 80u : 17u));
    source_clock(&b, 96000, b.frames, 65520 + 80*au);
    CHECK(b.layout == OOA_TRUEHD_SIGNALS && b.presentation == OOA_TRUEHD_FOURTH && b.substream_mask == 8);
    CHECK(!b.filter_tail && !b.delay_samples && !b.uninterpreted_extra);
    CHECK(b.channels == 3 && b.planes && !b.speaker_roles && b.slots);
    CHECK(b.slots[0].kind == OOA_OAMD_BED && b.slots[0].bed_role == OOA_BED_LFE);
    for (unsigned j = 1; j < 3; ++j)
        CHECK(b.slots[j].kind == OOA_OAMD_DYNAMIC && b.slots[j].dynamic_ordinal == j-1);
    for (unsigned j = 0; j < b.frames; ++j) {
        CHECK(b.planes[0][j] == (32 + au) / 512.f);
        CHECK(b.planes[1][j] == 64 / 512.f && b.planes[2][j] == -96 / 512.f);
    }
    if (au == 1) {
        CHECK(!b.oamd && !b.oamd_bytes && !b.offset_known);
    } else {
        const bytes payload = load(au ? "right96.oamd" : "left96.oamd");
        CHECK(b.oamd && b.oamd_bytes == payload.size && !memcmp(b.oamd, payload.data, payload.size));
        CHECK(b.offset_known && b.sample_offset == (au ? 11u : 61u));
    }
    return pos + size;
}

static void fourth96(void) {
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_TRUEHD_SIGNALS);
    c.required_flags = OOA_TRUEHD_FOURTH_96K;
    ooa_capability_query q = INIT(ooa_capability_query);
    q.feature = OOA_CAP_TRUEHD_DECODE;
    q.required_flags = c.required_flags;
    ooa_capability_info info = INIT(ooa_capability_info);
    if (api.abi_minor < 110) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported);
    q.required_flags |= OOA_TRUEHD_NATIVE_RATES;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    c.required_flags = q.required_flags;
    create(c, OOA_INVALID_ARGUMENT);
    q.required_flags = OOA_TRUEHD_FOURTH_96K;
    q.feature = OOA_CAP_TRUEHD_RENDER;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    q.feature = OOA_CAP_TRUEHD_BINAURAL;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    c.required_flags = OOA_TRUEHD_FOURTH_96K;
    for (unsigned p = OOA_TRUEHD_TWO; p <= OOA_TRUEHD_AUTO; ++p) {
        if (p == OOA_TRUEHD_FOURTH) continue;
        c.presentation = p;
        create(c, OOA_INVALID_ARGUMENT);
    }
    c.presentation = OOA_TRUEHD_FOURTH;
    c.layout = OOA_5_1;
    create(c, OOA_INVALID_ARGUMENT);
    c.layout = OOA_BINAURAL;
    create(c, OOA_INVALID_ARGUMENT);

    const bytes input = load("fourth96.thd");
    ooa_truehd_block b = INIT(ooa_truehd_block);
    uint32_t used;
    c = config(OOA_TRUEHD_FOURTH, OOA_TRUEHD_SIGNALS);
    ooa_truehd_reader* r = create(c, OOA_OK);
    CHECK(api.truehd_push(r, input.data, input.size, &used, &b) == OOA_UNSUPPORTED);
    api.truehd_destroy(r);

    c.required_flags = OOA_TRUEHD_FOURTH_96K;
    r = create(c, OOA_OK);
    uint32_t pos = fourth96_unit(r, &input, 0, 0, 0, c.epoch);
    CHECK(api.truehd_push(r, input.data + pos, 3, &used, &b) == OOA_NEED_INPUT && used == 3);
    ooa_truehd_reader* copy = NULL;
    CHECK(api.truehd_clone(r, 13, &copy) == OOA_OK && copy);

    /* Reconfigure the source clock across resets while the clone retains
       its old packet prefix, assignment and unwrapped sample clock. */
    for (unsigned i = 0; i < 2; ++i) {
        const bytes mixed = load(i ? "mixed96.thd" : "mixed.thd");
        CHECK(api.truehd_reset(r, 14+i) == OOA_OK);
        CHECK(api.truehd_push(r, mixed.data, mixed.size, &used, &b) == OOA_OK && used == mixed.size);
        CHECK(b.epoch == 14+i && !b.source_byte_offset && !b.output_sample && b.channels == 14);
        CHECK(b.frames == (40u << i) && b.sample_rate == (48000u << i) && b.substream_mask == 15);
        check_slots(&b);
        CHECK(api.truehd_finish(r, &b) == OOA_END);
    }
    api.truehd_destroy(r);
    pos = fourth96_unit(copy, &input, pos, 3, 1, 13);
    CHECK(fourth96_unit(copy, &input, pos, 0, 2, 13) == input.size);
    CHECK(api.truehd_finish(copy, &b) == OOA_END);
    api.truehd_destroy(copy);
}
#endif

#if OOA_ABI_MINOR >= 111
static void reject_clock(ooa_truehd_config c, const char* path, unsigned au, uint32_t stage) {
    const bytes input = load(path);
    ooa_truehd_reader* reader = create(c, OOA_OK);
    ooa_truehd_block b = INIT(ooa_truehd_block);
    uint32_t pos = 0, used;
    for (unsigned i = 0; i < au; ++i) {
        CHECK(api.truehd_push(reader, input.data + pos, input.size - pos, &used, &b) == OOA_OK);
        CHECK(used == unit_size(input.data + pos));
        pos += used;
    }
    CHECK(api.truehd_push(reader, input.data + pos, input.size - pos, &used, &b) == OOA_UNSUPPORTED);
    CHECK(used == unit_size(input.data + pos));
    ooa_diagnostic d = INIT(ooa_diagnostic);
    CHECK(api.truehd_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED);
    CHECK(d.epoch == c.epoch && d.byte_known && d.source_byte_offset == pos && d.stage == stage);
    CHECK(api.truehd_finish(reader, &b) == OOA_UNSUPPORTED);
    api.truehd_destroy(reader);
}

static void speaker_rates(unsigned render, unsigned ears) {
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_5_1);
    c.required_flags = OOA_TRUEHD_RENDER_96K;
    ooa_capability_query q = INIT(ooa_capability_query);
    q.feature = OOA_CAP_TRUEHD_RENDER;
    q.required_flags = c.required_flags;
    ooa_capability_info info = INIT(ooa_capability_info);
    if (api.abi_minor < 111) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    const uint32_t pcm = OOA_TRUEHD_EVOLUTION_PCM, metadata = OOA_TRUEHD_EVOLUTION_48K;
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == render);
    CHECK(supported(q.feature, c.required_flags | pcm) == render);
    CHECK(supported(q.feature, c.required_flags | metadata) == render);
    q.feature = OOA_CAP_TRUEHD_DECODE;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    q.feature = OOA_CAP_TRUEHD_BINAURAL;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    q.feature = OOA_CAP_TRUEHD_RENDER;
    ooa_truehd_config invalid = c;
    const uint32_t conflicts[] = {pcm, metadata, c.required_flags | pcm | metadata,
                                  c.required_flags | OOA_TRUEHD_FOURTH_96K};
    for (unsigned i = 0; i < sizeof(conflicts) / sizeof(*conflicts); ++i) {
        q.required_flags = invalid.required_flags = conflicts[i];
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(invalid, OOA_INVALID_ARGUMENT);
    }
    invalid = c;
    invalid.layout = OOA_TRUEHD_SIGNALS;
    create(invalid, OOA_INVALID_ARGUMENT);
    invalid.layout = OOA_BINAURAL;
    create(invalid, OOA_INVALID_ARGUMENT);
    if (!render) {
        create(c, OOA_UNSUPPORTED);
        return;
    }

    reject_clock(config(OOA_TRUEHD_FOURTH, OOA_5_1), "speaker96.thd", 0, OOA_STAGE_BASE);
    if (ears) reject_clock(config(OOA_TRUEHD_FOURTH, OOA_BINAURAL), "speaker96.thd", 0, OOA_STAGE_BASE);
    reject_clock(c, "fourth96.thd", 0, OOA_STAGE_CARRIER);
    reject_clock(c, "duration96.thd", 0, OOA_STAGE_CARRIER);
    offset_policy("untimed96.thd", offsetof(ooa_truehd_config, assume_au_offset), c.required_flags,
                  OOA_BINDING_UNRESOLVED);
    offset_policy("untimed96.thd", sizeof(c), c.required_flags, OOA_OK);
    offset_policy("aligned96.thd", sizeof(c), c.required_flags, OOA_OK);
    offset_policy("unaligned96.thd", sizeof(c), c.required_flags, OOA_BINDING_UNRESOLVED);
    stream(c, 96000, "speaker96.thd", "speaker96.pcm");
    stream(c, 96000, "motion96.thd", "motion96.pcm");
    c.required_flags = OOA_TRUEHD_RENDER_96K | pcm;
    stream(c, 96000, "offset96.thd", "offset-pcm96.pcm");
    stream(c, 96000, "pcm96.thd", "pcm96.pcm");
    reject_clock(c, "metadata96.thd", 1, OOA_STAGE_CARRIER);
    c.required_flags = OOA_TRUEHD_RENDER_96K | metadata;
    stream(c, 96000, "offset96.thd", "offset-metadata96.pcm");
    stream(c, 96000, "metadata96.thd", "metadata96.pcm");
    reject_clock(c, "pcm96.thd", 1, OOA_STAGE_CARRIER);
}
#endif

#if OOA_ABI_MINOR >= 114
static void headphone_impulse(void) {
    // One source sample on an odd restart. Both streams reach the same
    // output instant. The decimator contributes just its centre coefficient.
    float response[2][256 * 2];
    for (unsigned high = 0; high < 2; ++high) {
        const bytes input = load(high ? "one96.thd" : "one48.thd");
        ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_BINAURAL);
        c.binaural_filters = "oar-direct";
        c.required_flags = high ? OOA_TRUEHD_BINAURAL_96K : 0;
        ooa_truehd_reader* reader = create(c, OOA_OK);
        const unsigned latency = high ? 295 : 255;
        // An ABI 1.113 output buffer ends just before the new clock fields.
        ooa_truehd_block b = {.struct_size = offsetof(ooa_truehd_block, source_sample_rate),
                              .source_sample_rate = UINT32_MAX};
        uint32_t used;
        CHECK(api.truehd_push(reader, input.data, input.size, &used, &b) == OOA_OK && used == input.size);
        CHECK(b.written_size == b.struct_size && b.required_size == sizeof(b) && b.source_sample_rate == UINT32_MAX);
        CHECK(b.sample_rate == 48000 && b.output_sample == 5 && b.frames == 1 && b.delay_samples == latency);
        CHECK(!b.filter_tail && b.channels == 2 && !b.planes[0][0] && !b.planes[1][0]);
        CHECK(api.truehd_finish(reader, &b) == OOA_OK && b.filter_tail && b.output_sample == 6);
        CHECK(b.source_sample_rate == UINT32_MAX && b.frames == latency + 255);
        for (uint32_t n = 0; n < 256; ++n)
            for (unsigned ear = 0; ear < 2; ++ear)
                response[high][2*n + ear] = b.planes[ear][latency - 1 + n];
        CHECK(api.truehd_finish(reader, &b) == OOA_END);
        api.truehd_destroy(reader);
    }
    // 161-tap Kaiser low-pass, 22 kHz at 96 kHz, beta 10.06, unity DC gain.
    const double centre = 0.45833287841850523;
    double peak = 0;
    for (unsigned i = 0; i < 256*2; ++i) {
        CHECK(fabs(response[1][i] - centre * response[0][i]) < 2e-7);
        peak = fmax(peak, fabs(response[1][i]));
    }
    CHECK(peak > 1e-4);
}

static void binaural_rates(unsigned ears) {
    const uint32_t rate = OOA_TRUEHD_BINAURAL_96K;
    const uint32_t pcm = OOA_TRUEHD_EVOLUTION_PCM, metadata = OOA_TRUEHD_EVOLUTION_48K;
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_BINAURAL);
    ooa_capability_query q = INIT(ooa_capability_query);
    ooa_capability_info info = INIT(ooa_capability_info);
    q.feature = OOA_CAP_TRUEHD_BINAURAL;
    q.required_flags = c.required_flags = rate;
    if (api.abi_minor < 114) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(supported(q.feature, rate) == ears);
    CHECK(supported(q.feature, rate | pcm | OOA_TRUEHD_CLONEABLE) == ears);
    CHECK(supported(q.feature, rate | metadata | OOA_TRUEHD_CLONE_HEAD_POSES) == ears);
    q.feature = OOA_CAP_TRUEHD_DECODE;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    c.layout = OOA_TRUEHD_SIGNALS;
    create(c, OOA_INVALID_ARGUMENT);
    q.feature = OOA_CAP_TRUEHD_RENDER;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    c.layout = OOA_5_1;
    create(c, OOA_INVALID_ARGUMENT);
    q.feature = OOA_CAP_TRUEHD_BINAURAL;
    c.layout = OOA_BINAURAL;
    const uint32_t conflicts[] = {pcm, metadata, rate | pcm | metadata, rate | OOA_TRUEHD_RENDER_96K,
                                  rate | OOA_TRUEHD_FOURTH_96K, rate | OOA_TRUEHD_NATIVE_RATES};
    for (unsigned i = 0; i < sizeof(conflicts) / sizeof(*conflicts); ++i) {
        q.required_flags = c.required_flags = conflicts[i];
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_INVALID_ARGUMENT);
    }
    c.required_flags = rate;
    if (!ears) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    headphone_impulse();
    stream(c, 96000, "speaker96.thd", NULL);
    reject_clock(c, "offset96.thd", 0, OOA_STAGE_CARRIER);
    c.required_flags = rate | pcm;
    stream(c, 96000, "pcm96.thd", NULL);
    reject_clock(c, "metadata96.thd", 1, OOA_STAGE_CARRIER);
    c.required_flags = rate | metadata;
    stream(c, 96000, "metadata96.thd", NULL);
    reject_clock(c, "pcm96.thd", 1, OOA_STAGE_CARRIER);
}
#endif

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
    uint32_t rate, latency, tail;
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
    if (!out->frames) {
        out->first = b->output_sample;
        out->rate = b->sample_rate;
        out->latency = b->delay_samples;
    }
    CHECK(b->channels == 2 && b->sample_rate == out->rate && b->delay_samples == out->latency);
    CHECK(b->output_sample == out->first + (int64_t)out->frames);
    CHECK(!out->tail);
    if (b->filter_tail) {
        out->tail = b->frames;
        source_clock(b, 0, 0, 0);
    }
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
    CHECK(reference.rate == 48000 && reference.latency == delay);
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

#if OOA_ABI_MINOR >= 134
static void external_render(const char* path, const char* output, uint32_t rate, uint32_t flags,
                            uint32_t source_rate, int64_t source_first, uint32_t source_length) {
    const unsigned ratio = source_rate / rate;
    const int64_t first = source_first / ratio;
    const unsigned length = (source_length + ratio - 1) / ratio;
    // Separate ACN taps on both sides of the 256 and 512 sample boundaries.
    enum { taps = 517, count = 16 * taps };
    float left[count] = {0}, right[count] = {0};
    for (int k = 0; k < 16; ++k) {
        left[k*taps + (43*k)%taps] = (k+1) / 32.f;
        right[k*taps + taps-1 - 31*k] = -(k+1) / 64.f;
    }
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_BINAURAL);
    c.required_flags = OOA_TRUEHD_EXTERNAL_FILTERS | flags;
    c.binaural_left_acn = left;
    c.binaural_right_acn = right;
    c.binaural_values_per_ear = count;
    c.binaural_sample_rate = rate;
    ooa_truehd_reader* reader = create(c, OOA_OK);
    // Force the renderer to build a fresh convolution plan after the
    // caller has reused its storage. A retained pointer loses the response.
    memset(left, 0, sizeof(left));
    memset(right, 0, sizeof(right));
    CHECK(api.truehd_reset(reader, 17) == OOA_OK);
    const ooa_head_pose start = yaw(first, 0), end = yaw(first + 1536, acos(0.));
    CHECK(api.truehd_add_head_pose(reader, &start) == OOA_OK);
    CHECK(api.truehd_add_head_pose(reader, &end) == OOA_OK);
    size_t size;
    uint8_t* data = load_all(path, &size);
    const ears rendered = drive(reader, data, size, 0, NULL, NULL);
    const unsigned latency = delay + (ratio == 2 ? 40 : 0);
    CHECK(rendered.first == first && rendered.rate == rate && rendered.latency == latency);
    CHECK(rendered.tail == latency + taps - 1 && rendered.frames == length + rendered.tail);
    save(output, rendered.pcm, 2 * rendered.frames);
    free(rendered.pcm);
    free(data);
    api.truehd_destroy(reader);
}

static void external_filters(unsigned available) {
    const uint32_t ext = OOA_TRUEHD_EXTERNAL_FILTERS, down = OOA_TRUEHD_BINAURAL_96K;
    const uint32_t pcm = OOA_TRUEHD_EVOLUTION_PCM, metadata = OOA_TRUEHD_EVOLUTION_48K;
    ooa_capability_query q = INIT(ooa_capability_query);
    ooa_capability_info info = INIT(ooa_capability_info);
    ooa_truehd_config c = config(OOA_TRUEHD_FOURTH, OOA_BINAURAL);
    q.feature = OOA_CAP_TRUEHD_BINAURAL;
    q.required_flags = c.required_flags = ext;
    float bank[16 * 16] = {1};
    c.binaural_left_acn = c.binaural_right_acn = bank;
    c.binaural_values_per_ear = 16 * 16;
    c.binaural_sample_rate = 96000;
    if (api.abi_minor < 134) {
        CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
        create(c, OOA_UNSUPPORTED);
        return;
    }
    CHECK(supported(q.feature, ext) == available);
    CHECK(supported(q.feature, ext | pcm | OOA_TRUEHD_CLONE_HEAD_POSES) == available);
    CHECK(supported(q.feature, ext | down | metadata | OOA_TRUEHD_CLONEABLE) == available);
    q.required_flags = ext | pcm | metadata;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    q.feature = OOA_CAP_TRUEHD_RENDER;
    q.required_flags = ext;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    if (!available) {
        create(c, OOA_UNSUPPORTED);
        return;
    }
    ooa_truehd_config bad = c;
    bad.struct_size = offsetof(ooa_truehd_config, binaural_sample_rate) + 3;
    create(bad, OOA_ABI_MISMATCH);
    bad = c;
    bad.layout = OOA_7_1_4;
    create(bad, OOA_INVALID_ARGUMENT);
    bad = c;
    bad.binaural_filters = "oar-direct";
    create(bad, OOA_INVALID_ARGUMENT);
    bad = c;
    bad.binaural_right_acn = NULL;
    create(bad, OOA_INVALID_ARGUMENT);
    bad = c;
    bad.binaural_sample_rate = 44100;
    create(bad, OOA_INVALID_ARGUMENT);
    bad = c;
    bad.required_flags = 0;
    create(bad, OOA_INVALID_ARGUMENT);
    // The same backing storage under the previous ABI ends at speakers.
    bad.struct_size = offsetof(ooa_truehd_config, binaural_left_acn);
    api.truehd_destroy(create(bad, OOA_OK));
    bad = c;
    bad.required_flags |= down;
    create(bad, OOA_INVALID_ARGUMENT);
    bad = c;
    bad.required_flags |= pcm | metadata;
    create(bad, OOA_INVALID_ARGUMENT);
    bad = c;
    bad.binaural_values_per_ear++;
    create(bad, OOA_INVALID_ARGUMENT);
    bad.binaural_values_per_ear = UINT32_MAX;
    create(bad, OOA_INVALID_ARGUMENT);
    bank[255] = NAN;
    create(c, OOA_INVALID_ARGUMENT);
    bank[255] = 0;
    reject_clock(c, "one48.thd", 0, OOA_STAGE_OAR_RENDER);
    reject_clock(c, "offset96.thd", 0, OOA_STAGE_CARRIER);
    c.binaural_sample_rate = 48000;
    reject_clock(c, "one96.thd", 0, OOA_STAGE_OAR_RENDER);
    c.required_flags |= pcm;
    create(c, OOA_INVALID_ARGUMENT);
    external_render("one48.thd", "external48.pcm", 48000, 0, 48000, 5, 1);
    external_render("one48.thd", "external48-auto.pcm", 48000, down, 48000, 5, 1);
    external_render("high-band96.thd", "external-high-band96.pcm", 96000, 0, 96000, 0, 879);
    external_render("external-pcm.thd", "external96.pcm", 96000, pcm, 96000, 65521, 1903);
    external_render("external-metadata.thd", "external96-meta.pcm", 96000, metadata, 96000, 65521, 1903);
    external_render("external-pcm.thd", "external-down.pcm", 48000, pcm | down, 96000, 65521, 1903);
}
#endif

int main(void) {
    CHECK(ooa_get_api(1, 7, sizeof(api), &api) == OOA_OK && api.written_size >= sizeof(api));
    CHECK(api.truehd_create && api.truehd_destroy && api.truehd_push && api.truehd_finish &&
          api.truehd_reset && api.truehd_clone && api.truehd_diagnostic);
    CHECK(supported(OOA_CAP_TRUEHD_DECODE, 0));
    native_rates();
#if OOA_ABI_MINOR >= 110
    fourth96();
#endif
    const unsigned render = supported(OOA_CAP_TRUEHD_RENDER, 0);
    const unsigned isf = supported(OOA_CAP_TRUEHD_ISF, 0);
    const unsigned ears = supported(OOA_CAP_TRUEHD_BINAURAL, 0);
#if OOA_ABI_MINOR >= 111
    speaker_rates(render, ears);
#endif
#if OOA_ABI_MINOR >= 114
    binaural_rates(ears);
#endif
#if OOA_ABI_MINOR >= 134
    external_filters(ears);
#endif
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
#if OOA_ABI_MINOR >= 107
    if (api.abi_minor >= 107) {
        q.native_profile = OOA_NATIVE_RENDER_OOA_POLAR_V1;
        CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == render);
        CHECK(info.native_render_profile_known && info.native_render_profile == q.native_profile);
        polar_config(info.supported);
    }
#endif
    q.native_profile = UINT32_MAX;
    CHECK(api.query_capability(&q, &info) == OOA_OK && !info.supported);
    create(config(OOA_TRUEHD_EIGHT, OOA_5_1), OOA_INVALID_ARGUMENT);
    presentations();
    stream(config(OOA_TRUEHD_FOURTH, OOA_TRUEHD_SIGNALS), 48000, "timeline.thd", NULL);
    if (render) {
        stream(config(OOA_TRUEHD_FOURTH, OOA_5_1), 48000, "timeline.thd", "5.1.pcm");
        mixed_render(isf);
        // A shorter host configuration omits the opt-in and keeps strict timing.
        offset_policy("untimed.thd", offsetof(ooa_truehd_config, assume_au_offset), 0, OOA_BINDING_UNRESOLVED);
        offset_policy("untimed.thd", sizeof(ooa_truehd_config), 0, OOA_OK);
        offset_policy("aligned.thd", sizeof(ooa_truehd_config), 0, OOA_OK);
        offset_policy("unaligned.thd", sizeof(ooa_truehd_config), 0, OOA_BINDING_UNRESOLVED);
    } else {
        create(config(OOA_TRUEHD_FOURTH, OOA_5_1), OOA_UNSUPPORTED);
    }
    if (ears) {
        stream(config(OOA_TRUEHD_FOURTH, OOA_BINAURAL), 48000, "timeline.thd", "binaural.pcm");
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
