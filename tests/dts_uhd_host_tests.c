// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

enum { capacity = 96 * 1024, tick = 512, first_signal = 1 + 256 * 3 };
enum route { crossing, surrounds };
static const uint64_t epoch = UINT64_C(0x100000007), origin = UINT64_C(0x20000001d);
static const int64_t start = -123;
static const double gain[] = {23170.0 / 32768, 1.0};
static ooa_api_v1 api;

static uint32_t load(const char* dir, const char* name, uint8_t* data) {
    char path[4096];
    const int length = snprintf(path, sizeof(path), "%s/%s", dir, name);
    CHECK(length > 0 && (size_t)length < sizeof(path));
    FILE* file = fopen(path, "rb");
    CHECK(file);
    const uint32_t size = (uint32_t)fread(data, 1, capacity, file);
    CHECK(size && feof(file) && !ferror(file) && fclose(file) == 0);
    return size;
}

static int supported(uint32_t feature) {
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = feature};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    CHECK(api.query_capability(&query, &info) == OOA_OK);
    return info.supported != 0;
}

static ooa_dts_reader* create(uint32_t mode) {
    const ooa_dts_config cfg = {.struct_size = sizeof(cfg), .input_mode = mode, .presentation = OOA_DTS_UHD_OBJECTS,
                                .epoch = epoch, .start_sample = start, .source_byte_offset = origin};
    ooa_dts_reader* reader = NULL;
    CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
    return reader;
}

/* Object 7 selects waveform 1, object 11 selects 0, even when the
   predictive frame reverses the metadata order. Both live in chunk 3. */
static unsigned channel_of(uint64_t element) {
    CHECK(element == 1 + 256 * 7 || element == 1 + 256 * 11);
    return element == 1 + 256 * 7;
}

static double pcm(unsigned channel, unsigned index) {
    const double magnitude = ((channel ? 9000 : 3000) + index) / 32768.0;
    return ((index >> channel) & 1u) ? -magnitude : magnitude;
}

static unsigned waveform_at(const ooa_frame* frame, unsigned i, unsigned base, unsigned samples) {
    ooa_signal_view s = {.struct_size = sizeof(s)};
    CHECK(api.frame_signal(frame, i, &s) == OOA_OK && s.samples && s.sample_count == samples);
    CHECK(s.sample_stride == 1 && (s.signal_id == first_signal || s.signal_id == first_signal + 1));
    const unsigned waveform = (unsigned)(s.signal_id - first_signal);
    for (unsigned j = 0; j < samples; ++j) CHECK(s.samples[j] == pcm(waveform, base + j));
    return waveform;
}

static void waveforms(const ooa_frame* frame, unsigned base, unsigned samples) {
    const unsigned first = waveform_at(frame, 0, base, samples);
    CHECK(waveform_at(frame, 1, base, samples) != first);
}

static void endpoint(ooa_endpoint state, unsigned channel, enum route route, unsigned index) {
    const int rear = route == surrounds && index >= tick;
    const int left = (channel == 1) != (route == crossing && index >= tick);
    const double x = rear ? 0.9396926207859084 : 0.5; /* sin(110°), sin(30°) */
    const double y = rear ? -0.3420201433256687 : 0.8660254037844386;
    CHECK(fabs(state.position.x - (left ? -x : x)) < 1e-12);
    CHECK(fabs(state.position.y - y) < 1e-12 && state.position.z == 0);
    CHECK(state.gain == gain[channel]);
}

static void verify_timed(const ooa_frame* frame, enum route route, unsigned au, uint32_t offset, uint32_t bytes,
                         uint64_t expected_epoch, unsigned rate, unsigned period, unsigned periods) {
    const unsigned samples = period * periods;
    const unsigned base = route == crossing ? 0 : au * samples;
    ooa_frame_info info = {.struct_size = sizeof(info)};
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.profile == OOA_SCENE_PROFILE);
    CHECK(info.intent == OOA_COMPLETE_SCENE && info.base_decoded && info.scene_bound);
    CHECK(info.epoch == expected_epoch && info.start_sample == start + au * samples && info.sequence == au);
    CHECK(info.source_known && info.access_unit == au && info.source_byte_offset == origin + offset);
    CHECK(info.sample_rate == rate && info.sample_count == samples);
    CHECK(info.element_count == 2 && info.signal_count == 2 && info.update_count == 2 * periods);
    ooa_dts_info dts = {.struct_size = sizeof(dts)};
    CHECK(api.dts_frame_info(frame, &dts) == OOA_OK && dts.access_unit_bytes == bytes);
    CHECK(dts.profile == OOA_DTS_UHD_XLL && !dts.standard_heights && !dts.compatibility_fallback);
#if OOA_ABI_MINOR >= 39
    if (api.abi_minor >= 39) CHECK(!dts.uhd_pbr.enabled && !dts.uhd_pbr.muted);
#endif
#if OOA_ABI_MINOR >= 28
    if (api.abi_minor >= 28) {
        CHECK(dts.uhd_presentation_count == 1 && dts.uhd_selectable_mask == 1);
        CHECK(dts.uhd_presentation_index == 0 && dts.uhd_presentation_mask == 1 && dts.uhd_waveform_count == 2);
    }
#endif

    waveforms(frame, base, samples);
    unsigned elements = 0, updates = 0;
    for (unsigned i = 0; i < 2; ++i) {
        ooa_element_view e = {.struct_size = sizeof(e)};
        CHECK(api.frame_element(frame, i, &e) == OOA_OK && e.kind == OOA_OBJECT);
        const unsigned ch = channel_of(e.element_id);
        CHECK(e.signal_count == 1 && e.signal_ids && e.signal_ids[0] == first_signal + ch);
        elements |= 1u << ch;
    }
    CHECK(elements == 3);
    for (unsigned i = 0; i < info.update_count; ++i) {
        ooa_update_view u = {.struct_size = sizeof(u)};
        CHECK(api.frame_update(frame, i, &u) == OOA_OK && u.kind == OOA_PHYSICAL_LINEAR);
        CHECK(u.absolute_time_known && u.begin_sample == u.end_sample);
        const unsigned ch = channel_of(u.element_id);
        CHECK(u.begin_sample >= info.start_sample && u.begin_sample < info.start_sample + samples);
        const unsigned step = (unsigned)(u.begin_sample - info.start_sample) / period;
        CHECK(u.activation == (step ? OOA_UPDATE : OOA_INITIAL));
        CHECK(u.begin_sample == info.start_sample + step * period);
        const unsigned position_tick = (route == crossing ? step : au) * tick;
        endpoint(u.first, ch, route, position_tick);
        endpoint(u.last, ch, route, position_tick);
        updates |= 1u << (2 * step + ch);
    }
    CHECK(updates == (1u << info.update_count) - 1);
}

static void verify(const ooa_frame* frame, enum route route, unsigned au, uint32_t offset, uint32_t bytes,
                   uint64_t expected_epoch) {
    verify_timed(frame, route, au, offset, bytes, expected_epoch, 48000, tick, route == crossing ? 2 : 1);
}

static void render(ooa_frame* const frames[2], enum route route) {
    const ooa_render_config cfg = {.struct_size = sizeof(cfg), .profile = OOA_SCENE_PROFILE,
                                   .sample_rate = 48000, .epoch = epoch, .layout = OOA_5_1};
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK && renderer);
    const uint32_t roles[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE,
                              OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT};
    float audio[6][2 * tick];
    float* planes[6];
    for (unsigned c = 0; c < 6; ++c) {
        ooa_speaker_view speaker = {.struct_size = sizeof(speaker)};
        CHECK(api.renderer_speaker(renderer, c, &speaker) == OOA_OK && speaker.speaker.role == roles[c]);
        planes[c] = audio[c];
    }
    const unsigned samples = route == crossing ? 2 * tick : tick;
    const ooa_audio_buffer buffer = {sizeof(buffer), 6, samples, planes, NULL};
    ooa_render_result out = {.struct_size = sizeof(out)};
    for (unsigned au = 0; au < 2; ++au) {
        CHECK(api.renderer_process(renderer, frames[au], &buffer, &out) == OOA_OK);
        CHECK(out.epoch == epoch && out.start_sample == start + au * samples);
        CHECK(out.output_frames == samples && out.delay_samples == 0);
        for (unsigned i = 0; i < samples; ++i) {
            const unsigned index = route == crossing ? i : au * tick + i;
            const unsigned left = route == surrounds && au ? 4 : 0;
            const unsigned swapped = route == crossing && i >= tick;
            for (unsigned c = 0; c < 6; ++c) {
                double expected = 0;
                if (c == left + swapped) expected = pcm(1, index);
                if (c == left + 1 - swapped) expected = pcm(0, index) * gain[0];
                CHECK(fabs(audio[c][i] - expected) < 1e-6);
            }
        }
    }
    CHECK(api.renderer_drain(renderer, &out) == OOA_END);
    api.renderer_destroy(renderer);
}

static void stream(const uint8_t* data, uint32_t size, uint32_t split, enum route route, uint32_t chunk) {
    ooa_dts_reader* reader = create(OOA_BYTE_STREAM);
    uint32_t offset = 0, au = 0;
    for (;;) {
        ooa_frame* frame = NULL;
        ooa_status status;
        if (offset < size) {
            const uint32_t count = size - offset < chunk ? size - offset : chunk;
            uint32_t used;
            status = api.dts_push(reader, data + offset, count, &used, &frame);
            CHECK(used && used <= count);
            offset += used;
            if (status == OOA_NEED_INPUT) {
                CHECK(!frame && used == count);
                continue;
            }
        } else {
            status = api.dts_finish(reader, &frame);
            if (status == OOA_END) {
                CHECK(!frame && au == 2);
                break;
            }
        }
        CHECK(status == OOA_OK && frame && au < 2);
        verify(frame, route, au, au ? split : 0, au ? size - split : split, epoch);
        api.frame_release(frame);
        ++au;
    }
    api.dts_destroy(reader);
}

static void truncated_update(const uint8_t* data, uint32_t size, uint32_t split) {
    ooa_dts_reader* reader = create(OOA_BYTE_STREAM);
    ooa_frame* held = NULL;
    uint32_t used;
    CHECK(api.dts_push(reader, data, split, &used, &held) == OOA_OK && held && used == split);
    ooa_frame* out = held;
    const uint32_t rest = size - split - 1;
    CHECK(api.dts_push(reader, data + split, rest, &used, &out) == OOA_NEED_INPUT && !out && used == rest);
    CHECK(api.dts_finish(reader, &out) == OOA_TRUNCATED && !out);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.dts_diagnostic(reader, &d) == OOA_OK && d.status == OOA_TRUNCATED && d.stage == OOA_STAGE_FRAMING);
    CHECK(d.byte_known && d.source_byte_offset == origin + split && d.au_known && d.access_unit == 1);
    CHECK(d.sample_known && d.sample == start + tick);
    api.dts_destroy(reader);
    verify(held, surrounds, 0, 0, split, epoch);
    api.frame_release(held);
}

static void packets(const uint8_t* data, uint32_t size, uint32_t split, enum route route) {
    ooa_dts_reader* reader = create(OOA_ACCESS_UNIT);
    ooa_frame* frames[2] = {NULL, NULL};
    uint32_t used;
    CHECK(api.dts_push(reader, data, split, &used, &frames[0]) == OOA_OK && frames[0] && used == split);
    CHECK(api.dts_push(reader, data + split, size - split, &used, &frames[1]) == OOA_OK && frames[1]);
    CHECK(used == size - split);
    ooa_frame* out = frames[0];
    CHECK(api.dts_finish(reader, &out) == OOA_END && !out);

    /* Reset discards predictive history. A packet must contain exactly one AU. */
    CHECK(api.dts_reset(reader, epoch + 1, 7, 43) == OOA_OK);
    const unsigned skip = route == surrounds ? split : 0;
    out = frames[0];
    CHECK(api.dts_push(reader, data + skip, size - skip, &used, &out) == OOA_CORRUPT && !out);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.dts_diagnostic(reader, &d) == OOA_OK && d.status == OOA_CORRUPT && d.stage == OOA_STAGE_FRAMING);
    CHECK(d.epoch == epoch + 1 && d.au_known && d.access_unit == 0 && d.sample_known && d.sample == 7);
    CHECK(d.byte_known && d.source_byte_offset == 43 + split - skip);
    CHECK(api.dts_push(reader, data, split, &used, &out) == OOA_INVALID_STATE && !used && !out);
    CHECK(api.dts_reset(reader, epoch, start, origin) == OOA_OK);
    CHECK(api.dts_push(reader, data, split, &used, &out) == OOA_OK && out && used == split);
    api.frame_release(out);
    api.dts_destroy(reader);

    verify(frames[0], route, 0, 0, split, epoch);
    verify(frames[1], route, 1, split, size - split, epoch);
    if (supported(OOA_CAP_SCENE_RENDER)) render(frames, route);
    api.frame_release(frames[0]);
    api.frame_release(frames[1]);
}

static void damaged_payload(uint8_t* data, uint32_t split, uint32_t mode) {
    ooa_dts_reader* reader = create(mode);
    ooa_frame* frame = NULL;
    uint32_t used;
    CHECK(api.dts_push(reader, data, split, &used, &frame) == OOA_OK && frame);
    api.frame_release(frame);
    // Crossing frame: 40 bytes of FTOC and metadata, then the XLL common header.
    data[split + 40 + 15] ^= 1;
    CHECK(api.dts_push(reader, data + split, split, &used, &frame) == OOA_CORRUPT && !frame);
    data[split + 40 + 15] ^= 1;
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.dts_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_BASE);
    CHECK(d.source_byte_offset == origin + split && d.access_unit == 1 && d.sample == start + 2 * tick);
    api.dts_destroy(reader);
}

#if OOA_ABI_MINOR >= 10
/* Four PCM samples per clock tick. Clone one byte before the final
   AU is complete, including the 16,384-sample single-packet case. */
static void quad_rates(const char* dir, uint8_t* data) {
    const struct { const char* name; unsigned rate, periods; } cases[] = {
        {"objects-128000.dtsuhd", 128000, 1},
        {"objects-176400.dtsuhd", 176400, 1},
        {"objects-192000.dtsuhd", 192000, 1},
        {"objects-192000-long.dtsuhd", 192000, 8}
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const uint32_t size = load(dir, cases[i].name, data);
        const int pair = cases[i].periods == 1;
        ooa_dts_reader* reader = create(OOA_BYTE_STREAM);
        ooa_frame* frame = NULL;
        uint32_t offset = 0, used;
        if (pair) {
            CHECK(api.dts_push(reader, data, size, &offset, &frame) == OOA_OK && frame);
            verify_timed(frame, surrounds, 0, 0, offset, epoch, cases[i].rate, 4 * tick, 1);
            api.frame_release(frame);
        }
        CHECK(size > offset + 1);
        const uint32_t prefix = size - offset - 1;
        CHECK(api.dts_push(reader, data + offset, prefix, &used, &frame) == OOA_NEED_INPUT);
        CHECK(used == prefix && !frame);
        ooa_dts_reader* copy = NULL;
        CHECK(api.dts_clone(reader, epoch + 1, &copy) == OOA_OK && copy);
        api.dts_destroy(reader);
        CHECK(api.dts_push(copy, data + size - 1, 1, &used, &frame) == OOA_OK && used == 1 && frame);
        ooa_frame* end = NULL;
        CHECK(api.dts_finish(copy, &end) == OOA_END && !end);
        api.dts_destroy(copy);
        verify_timed(frame, pair ? surrounds : crossing, pair ? 1 : 0, offset, size - offset, epoch + 1,
                     cases[i].rate, 4 * tick, cases[i].periods);
        api.frame_release(frame);
    }
}

static void checkpoint(const uint8_t* data, uint32_t size, uint32_t split, uint32_t mode, uint32_t prefix) {
    ooa_dts_reader* source = create(mode);
    ooa_frame* frame = NULL;
    uint32_t used;
    CHECK(api.dts_push(source, data, split, &used, &frame) == OOA_OK && frame && used == split);
    api.frame_release(frame);
    if (prefix) {
        CHECK(api.dts_push(source, data + split, prefix, &used, &frame) == OOA_NEED_INPUT);
        CHECK(!frame && used == prefix);
    }
    ooa_dts_reader* copy = NULL;
    CHECK(api.dts_clone(source, epoch + 1, &copy) == OOA_OK && copy && copy != source);
    if (!prefix) {
        /* A short packet fails immediately. A stream waits for EOF.
           Both diagnostics refer to the start of the predictive AU. */
        ooa_dts_reader* partial = NULL;
        CHECK(api.dts_clone(copy, epoch + 2, &partial) == OOA_OK && partial);
        ooa_status status = api.dts_push(partial, data + split, 1, &used, &frame);
        CHECK(!frame && used == 1);
        if (mode == OOA_BYTE_STREAM) {
            CHECK(status == OOA_NEED_INPUT);
            status = api.dts_finish(partial, &frame);
        }
        CHECK(status == OOA_TRUNCATED && !frame);
        ooa_diagnostic d = {.struct_size = sizeof(d)};
        CHECK(api.dts_diagnostic(partial, &d) == OOA_OK && d.epoch == epoch + 2);
        CHECK(d.byte_known && d.source_byte_offset == origin + split && d.access_unit == 1 && d.sample == start + tick);
        ooa_dts_reader* invalid = partial;
        CHECK(api.dts_clone(partial, epoch + 3, &invalid) == OOA_INVALID_STATE && !invalid);
        api.dts_destroy(partial);
    }

    /* Destroy the original before resuming the copy. The update carries
       only new azimuths, inheriting both chunk IDs, gains and smoothing. */
    const uint32_t remaining = size - split - prefix;
    for (unsigned i = 0; i < 2; ++i) {
        ooa_dts_reader* reader = i ? copy : source;
        CHECK(api.dts_push(reader, data + split + prefix, remaining, &used, &frame) == OOA_OK);
        CHECK(frame && used == remaining);
        verify(frame, surrounds, 1, split, size - split, epoch + i);
        for (unsigned j = 0; j < 2; ++j) {
            ooa_element_view e = {.struct_size = sizeof(e)};
            CHECK(api.frame_element(frame, j, &e) == OOA_OK);
            CHECK(e.gain_smoothing == (channel_of(e.element_id) ? 0.9999 : 0.9978));
        }
        api.frame_release(frame);
        CHECK(api.dts_finish(reader, &frame) == OOA_END && !frame);
        ooa_dts_reader* invalid = reader;
        CHECK(api.dts_clone(reader, epoch + 2, &invalid) == OOA_INVALID_STATE && !invalid);
        api.dts_destroy(reader);
    }
}

static void checkpoints(const char* dir, uint8_t* data) {
    const uint32_t size = load(dir, "smooth.dtsuhd", data);
    const uint32_t split = size / 2 + 8;
    CHECK(split + 1 < size);
    checkpoint(data, size, split, OOA_ACCESS_UNIT, 0);
    checkpoint(data, size, split, OOA_BYTE_STREAM, 0);
    checkpoint(data, size, split, OOA_BYTE_STREAM, 1);
    checkpoint(data, size, split, OOA_BYTE_STREAM, size - split - 1);
}
#endif

#if OOA_ABI_MINOR >= 36
static const ooa_dts_uhd_object* object_at(ooa_array objects, unsigned index) {
    CHECK(objects.data && index < objects.count && objects.stride >= sizeof(ooa_dts_uhd_object));
    const uint8_t* bytes = objects.data;
    const ooa_dts_uhd_object* entry = (const ooa_dts_uhd_object*)(bytes + index * objects.stride);
    CHECK(entry->struct_size >= sizeof(*entry) && entry->struct_size <= objects.stride);
    return entry;
}
#endif

#if OOA_ABI_MINOR >= 11
static void selection(const char* dir, uint8_t* data) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_DTS_UHD_OBJECTS,
        .required_flags = OOA_DTS_SELECT_OBJECTS | OOA_FRAME_GAIN_SMOOTHING | OOA_SCENE_CLONEABLE};
    ooa_capability_info cap = {.struct_size = sizeof(cap)};
    CHECK(api.query_capability(&query, &cap) == OOA_OK && cap.supported);
    query.feature = OOA_CAP_SCENE_RENDER;
    CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);

    ooa_dts_config c = {.struct_size = sizeof(c), .input_mode = OOA_BYTE_STREAM,
                        .presentation = OOA_DTS_UHD_OBJECTS, .object_count = 1, .object_ids = {255}};
    ooa_dts_reader* reader = NULL;
    CHECK(api.dts_create(&c, &reader) == OOA_INVALID_ARGUMENT && !reader); // Missing opt-in.
    c.required_flags = OOA_DTS_SELECT_OBJECTS;
    c.struct_size = offsetof(ooa_dts_config, object_ids) + sizeof(c.object_ids) - 1;
    CHECK(api.dts_create(&c, &reader) == OOA_ABI_MISMATCH && !reader);
    c.struct_size = sizeof(c);
    c.object_count = 0;
    CHECK(api.dts_create(&c, &reader) == OOA_INVALID_ARGUMENT && !reader);
    c.object_count = OOA_DTS_MAX_OBJECT_IDS + 1;
    CHECK(api.dts_create(&c, &reader) == OOA_INVALID_ARGUMENT && !reader);
    c.object_count = 2;
    c.object_ids[1] = 255;
    CHECK(api.dts_create(&c, &reader) == OOA_INVALID_ARGUMENT && !reader);
    c.object_count = 1;
    c.presentation = OOA_DTS_AUTO;
    CHECK(api.dts_create(&c, &reader) == OOA_UNSUPPORTED && !reader);
    c.presentation = OOA_DTS_UHD_OBJECTS;
    CHECK(api.dts_create(&c, &reader) == OOA_OK && reader);
    c.object_ids[0] = 15; // The reader owns its selection, including across reset.
    CHECK(api.dts_reset(reader, epoch, start, origin) == OOA_OK);

    const uint32_t size = load(dir, "groups.dtsuhd", data);
    const uint32_t members = (1u << 7) | (1u << 11) | (1u << 15);
    const uint32_t parents = UINT32_C(0x80000001); // Group IDs 224 and 255.
    const uint32_t selected[] = {1u << 7, 1u << 11, 0, 1u << 11};
    const size_t old = offsetof(ooa_dts_info, available_ids);
    const size_t active = offsetof(ooa_dts_info, active_ids);
    ooa_dts_info info = {.struct_size = sizeof(info)};
    const size_t ids_end = active + sizeof(info.active_ids);
    uint32_t offset = 0;
    ooa_frame* first = NULL;
    for (unsigned au = 0; au < 4; ++au) {
        uint32_t consumed = 0;
        ooa_frame* frame = NULL;
        CHECK(api.dts_push(reader, data + offset, size - offset, &consumed, &frame) == OOA_OK);
        CHECK(frame && consumed && consumed <= size - offset);
        offset += consumed;
        CHECK(api.dts_frame_info(frame, &info) == OOA_OK && info.written_size >= ids_end);
        if (api.abi_minor == OOA_ABI_MINOR) CHECK(info.required_size == sizeof(info));
        CHECK(info.written_size == (info.required_size < sizeof(info) ? info.required_size : sizeof(info)));
#if OOA_ABI_MINOR >= 14
        if (api.abi_minor >= 14)
            CHECK(info.written_size >= ids_end + sizeof(info.hd_fold) && info.hd_fold == OOA_DTS_FOLD_NONE);
#endif
#if OOA_ABI_MINOR >= 15
        if (api.abi_minor >= 15)
            CHECK(info.written_size >= offsetof(ooa_dts_info, hd_position_mask) + sizeof(info.hd_position_mask) &&
                  !info.hd_declarations && !info.hd_position_mask);
#endif
#if OOA_ABI_MINOR >= 16
        if (api.abi_minor >= 16)
            CHECK(info.written_size >= offsetof(ooa_dts_info, hd_au_flags) + sizeof(info.hd_au_flags) &&
                  !info.hd_au_flags);
#endif
#if OOA_ABI_MINOR >= 28
        if (api.abi_minor >= 28)
            CHECK(info.uhd_presentation_index == UINT32_MAX && info.uhd_presentation_mask == 1);
#endif
        for (unsigned i = 0; i < 8; ++i) {
            CHECK(info.available_ids[i] == (i == 7 ? parents : i == 0 ? members : 0));
            CHECK(info.active_ids[i] == (i == 7 ? parents : i == 0 ? selected[au] : 0));
        }
#if OOA_ABI_MINOR >= 36
        if (api.abi_minor >= 36) {
            /* Inactive and inherited objects are included, group IDs are separate. */
            CHECK(info.uhd_objects.count == 3);
            uint32_t seen = 0;
            for (unsigned i = 0; i < info.uhd_objects.count; ++i) {
                const ooa_dts_uhd_object* o = object_at(info.uhd_objects, i);
                CHECK(o->object_id < 32 && !o->interactive && !o->loudness_present);
                seen |= UINT32_C(1) << o->object_id;
            }
            CHECK(seen == members);
        }
#endif
        if (!au) first = frame;
        else api.frame_release(frame);
    }
    CHECK(offset == size);
    api.dts_destroy(reader);

    // A retained frame owns its ID sets. A partial array or fold field
    // stays untouched, including when a newer host loads an older library.
    for (size_t n = old; n < sizeof(ooa_dts_info); ++n) {
        ooa_dts_info view;
        memset(&view, 0xcc, sizeof(view));
        view.struct_size = (uint32_t)n;
        CHECK(api.dts_frame_info(first, &view) == OOA_OK);
        size_t room = n < info.written_size ? n : info.written_size;
#if OOA_ABI_MINOR >= 27
        const size_t codes = offsetof(ooa_dts_info, uhd_scale_codes);
        if (room > codes && room < codes + sizeof(view.uhd_scale_codes)) room = codes;
#endif
#if OOA_ABI_MINOR >= 29
        const size_t studios = offsetof(ooa_dts_info, uhd_studios);
        if (room > studios && room < studios + sizeof(view.uhd_studios)) room = studios;
#endif
#if OOA_ABI_MINOR >= 36
        const size_t objects = offsetof(ooa_dts_info, uhd_objects);
        if (room > objects && room < objects + sizeof(view.uhd_objects)) room = objects;
#endif
#if OOA_ABI_MINOR >= 37
        const size_t metadata = offsetof(ooa_dts_info, uhd_static_metadata);
        if (room > metadata && room < metadata + sizeof(view.uhd_static_metadata)) room = metadata;
#endif
#if OOA_ABI_MINOR >= 39
        const size_t pbr = offsetof(ooa_dts_info, uhd_pbr);
        if (room > pbr && room < pbr + sizeof(view.uhd_pbr)) room = pbr;
#endif
#if OOA_ABI_MINOR >= 42
        const size_t exss = offsetof(ooa_dts_info, exss);
        if (room > exss && room < exss + sizeof(view.exss)) room = exss;
#endif
#if OOA_ABI_MINOR >= 44
        const size_t drc = offsetof(ooa_dts_info, exss_drc);
        if (room > drc && room < drc + sizeof(view.exss_drc)) room = drc;
#endif
#if OOA_ABI_MINOR >= 45
        const size_t xll = offsetof(ooa_dts_info, exss_xll);
        if (room > xll && room < xll + sizeof(view.exss_xll)) room = xll;
#endif
#if OOA_ABI_MINOR >= 122
        const size_t clock = offsetof(ooa_dts_info, uhd_clock);
        if (room > clock && room < clock + sizeof(view.uhd_clock)) room = clock;
#endif
        CHECK(view.written_size == (n < active ? old : n < ids_end ? active : room - room % sizeof(uint32_t)));
        CHECK(view.required_size == info.required_size);
        CHECK(view.profile == OOA_DTS_UHD_XLL && view.access_unit_bytes > 0);
        if (n >= active) CHECK(view.available_ids[7] == parents);
        if (n >= ids_end) CHECK(view.active_ids[0] == selected[0]);
        for (size_t i = view.written_size; i < sizeof(view); ++i)
            CHECK(((const unsigned char*)&view)[i] == 0xcc);
    }
    CHECK(api.dts_frame_info(first, &info) == OOA_OK && info.active_ids[0] == selected[0]);
    api.frame_release(first);
}
#endif

#if OOA_ABI_MINOR >= 26
static void indexed_frame(const ooa_frame* frame, unsigned au, uint64_t stream_epoch, uint32_t flags) {
    const int selected = (flags & OOA_DTS_SELECT_OBJECTS) != 0;
    const int wide = (flags & OOA_DTS_UHD_INDEX_COUNT) != 0;
    const unsigned count = selected ? 2 : 3;
    ooa_frame_info f = {.struct_size = sizeof(f)};
    CHECK(api.frame_info(frame, &f) == OOA_OK && f.intent == OOA_COMPLETE_SCENE && f.scene_bound);
    CHECK(f.epoch == stream_epoch && f.access_unit == au && f.start_sample == start + au * tick);
    CHECK(f.sample_rate == 48000 && f.sample_count == tick && f.signal_count == 2);
    CHECK(f.element_count == count && f.update_count == count);
    ooa_dts_info info = {.struct_size = sizeof(info)};
    CHECK(api.dts_frame_info(frame, &info) == OOA_OK && info.profile == OOA_DTS_UHD_XLL);
    CHECK(info.available_ids[0] == ((1u << 7) | (1u << 11)));
    CHECK(info.active_ids[0] == (selected ? 1u << 7 : info.available_ids[0]));
    waveforms(frame, au * tick, tick);

    /* Slots 0 and 1 share waveform 1. The static object uses waveform 0.
       In AU 2 slot 1 keeps its identity and position while its gain drops. */
    enum { slot0 = 1 + 256 * 7, slot1 = slot0 + 1, right = 1 + 256 * 11 };
    unsigned seen = 0;
    for (unsigned i = 0; i < count; ++i) {
        ooa_element_view e = {.struct_size = sizeof(e)};
        CHECK(api.frame_element(frame, i, &e) == OOA_OK && e.kind == OOA_OBJECT);
        CHECK(e.element_id == slot0 || e.element_id == slot1 || e.element_id == right);
        seen |= e.element_id == right ? 4u : e.element_id == slot1 ? 2u : 1u;
        const unsigned wave = e.element_id == right ? 0 : 1;
        CHECK(e.signal_count == 1 && e.signal_ids && e.signal_ids[0] == first_signal + wave);
        CHECK(e.gain_smoothing == (e.element_id == right ? 0.0 : 0.9978));

        ooa_update_view u = {.struct_size = sizeof(u)};
        CHECK(api.frame_update(frame, i, &u) == OOA_OK && u.element_id == e.element_id);
        CHECK(u.activation == OOA_INITIAL && u.kind == OOA_PHYSICAL_LINEAR);
        CHECK(u.absolute_time_known && u.begin_sample == f.start_sample && u.end_sample == f.start_sample);
        const double radians = 3.14159265358979323846 / 180;
        const double az = radians * (e.element_id == right ? 30 : wide && e.element_id == slot0 ? -27 : 0);
        const double el = radians * (!wide && e.element_id == slot1 ? -78 : 0);
        CHECK(fabs(u.first.position.x - sin(az) * cos(el)) < 1e-12);
        CHECK(fabs(u.first.position.y - cos(az) * cos(el)) < 1e-12);
        CHECK(fabs(u.first.position.z - sin(el)) < 1e-12);
        CHECK(u.first.gain == (au == 2 && e.element_id == slot1 ? 0 : 1));
    }
    CHECK(seen == (1u << count) - 1);
}

typedef void (*frame_inspector)(const ooa_frame*, unsigned, uint64_t, uint32_t);

static void verify_stream(ooa_dts_reader* reader, const uint8_t* data, uint32_t size,
                          uint32_t flags, unsigned units, frame_inspector inspect) {
    uint32_t used, offset = 0;
    ooa_frame* frame = NULL;
    for (unsigned au = 0; au < units; ++au) {
        CHECK(api.dts_push(reader, data + offset, size - offset, &used, &frame) == OOA_OK && frame);
        CHECK(used && used <= size - offset);
        offset += used;
        if (!au) {
            ooa_dts_reader* copy = NULL;
            CHECK(api.dts_clone(reader, epoch + 1, &copy) == OOA_OK && copy);
            api.dts_destroy(reader);
            reader = copy;
        }
        inspect(frame, au, epoch + (au != 0), flags);
        api.frame_release(frame);
    }
    CHECK(offset == size && api.dts_finish(reader, &frame) == OOA_END && !frame);
    CHECK(api.dts_reset(reader, epoch + 2, start, origin) == OOA_OK);
    CHECK(api.dts_push(reader, data, size, &used, &frame) == OOA_OK && frame);
    api.dts_destroy(reader);
    inspect(frame, 0, epoch + 2, flags);
    api.frame_release(frame);
}

static void indexed_stream(const uint8_t* data, uint32_t size, uint32_t flags, unsigned units,
                           frame_inspector inspect) {
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_DTS_UHD_OBJECTS,
        .required_flags = flags | OOA_FRAME_GAIN_SMOOTHING | OOA_SCENE_CLONEABLE};
    ooa_capability_info cap = {.struct_size = sizeof(cap)};
    const ooa_dts_config cfg = {.struct_size = sizeof(cfg), .input_mode = OOA_BYTE_STREAM, .epoch = epoch,
        .presentation = OOA_DTS_UHD_OBJECTS, .required_flags = flags, .start_sample = start,
        .source_byte_offset = origin, .object_count = (flags & OOA_DTS_SELECT_OBJECTS) != 0, .object_ids = {7}};
    ooa_dts_reader* reader = NULL;
    CHECK(api.query_capability(&query, &cap) == OOA_OK && cap.supported);
    CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
    verify_stream(reader, data, size, flags, units, inspect);
}

static void index_widths(const char* dir, uint8_t* data) {
    const uint32_t both = OOA_DTS_UHD_INDEX_LAST | OOA_DTS_UHD_INDEX_COUNT;
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_DTS_UHD_OBJECTS,
                                  .required_flags = both};
    ooa_capability_info cap = {.struct_size = sizeof(cap)};
    ooa_dts_config cfg = {.struct_size = sizeof(cfg), .input_mode = OOA_BYTE_STREAM, .epoch = epoch,
                          .presentation = OOA_DTS_UHD_OBJECTS, .required_flags = both,
                          .start_sample = start, .source_byte_offset = origin, .object_ids = {7}};
    ooa_dts_reader* reader = NULL;
    CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    query.feature = OOA_CAP_DTS_DECODE;
    cfg.presentation = OOA_DTS_NATIVE_XLL_V1;
    query.required_flags = cfg.required_flags = OOA_DTS_UHD_INDEX_LAST;
    CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);

    const uint32_t size = load(dir, "index-ambiguous.dtsuhd", data);
    ooa_frame* frame = NULL;
    uint32_t used;
    reader = create(OOA_BYTE_STREAM);
    CHECK(api.dts_push(reader, data, size, &used, &frame) == OOA_UNSUPPORTED && !frame && used && used < size);
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.dts_diagnostic(reader, &d) == OOA_OK && d.status == OOA_UNSUPPORTED && d.stage == OOA_STAGE_CARRIER);
    CHECK(d.byte_known && d.source_byte_offset == origin && d.au_known && !d.access_unit);
    CHECK(api.dts_push(reader, data, size, &used, &frame) == OOA_INVALID_STATE && !used && !frame);
    CHECK(api.dts_reset(reader, epoch + 1, start, origin) == OOA_OK);
    static uint8_t ordinary[capacity];
    const uint32_t length = load(dir, "movement.dtsuhd", ordinary);
    CHECK(api.dts_push(reader, ordinary, length, &used, &frame) == OOA_OK && frame);
    verify(frame, surrounds, 0, 0, length / 2 + 8, epoch + 1);
    api.frame_release(frame);
    api.dts_destroy(reader);

    const uint32_t modes[] = {OOA_DTS_UHD_INDEX_LAST, OOA_DTS_UHD_INDEX_COUNT,
                              OOA_DTS_UHD_INDEX_LAST | OOA_DTS_SELECT_OBJECTS,
                              OOA_DTS_UHD_INDEX_COUNT | OOA_DTS_SELECT_OBJECTS};
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i)
        indexed_stream(data, size, modes[i], 3, indexed_frame);
}
#endif

#if OOA_ABI_MINOR >= 30
enum mix_kind {
    no_rem, stereo_rem, smooth_rem, point_rem, multipoint_rem, multipoint_smooth,
    enhanced_snap, enhanced_multi, enhanced_width, enhanced_arc, enhanced_rem
};
struct mix_case {
    const char* name;
    unsigned inputs, selected, active, representation;
    const unsigned* roles; /* A bed's speaker order, or NULL for HOA. */
    unsigned channel_mask;
    enum mix_kind kind;
};

static double mix_input(unsigned inputs, unsigned channel, unsigned sample) {
    if (inputs == 2) return pcm(channel, sample);
    const double magnitude = (1000 * (channel + 1) + sample) / 32768.0;
    return ((sample >> channel) & 1u) ? -magnitude : magnitude;
}

static double mix_level(unsigned step) {
    static const unsigned levels[] = {32768, 23170, 23170, 16423, 16423, 32768};
    return levels[step] / 32768.0;
}

static double mix_output(const struct mix_case* c, unsigned channel, unsigned sample) {
    const double level = mix_level(sample / tick);
    if (c->roles || c->inputs != 2) return level * mix_input(c->inputs, channel, sample);
    /* The two-input HOA vector uses a signed adaptor with a silent Z row. */
    const double a = pcm(0, sample), b = pcm(1, sample);
    const double rows[] = {32846 * (a + b), 46340 * (a - b), 0, -32846 * b};
    return level * rows[channel] / 32768.0;
}

#if OOA_ABI_MINOR >= 31
/* The stereo bus reverses at tick 1. In the smoothed vectors, tick 3
   retains only the first input on the left. Tick 4 restores both rows. */
static void stereo_exception(ooa_array mixes, unsigned au, const struct mix_case* test) {
    const int bed = test->roles != NULL;
    const double q = 23170.0 / 32768, p = 16423.0 / 32768;
    const double channels[][2] = {{q, q}, {1, 0}, {0, 1}, {p, 0}, {0, -p}};
    const double field[][2] = {{1, -p}, {q, 1}};
    CHECK(mixes.count == 2 && mixes.data && mixes.stride >= sizeof(ooa_layout_mix));
    for (unsigned i = 0; i < mixes.count; ++i) {
        const ooa_layout_mix* m = (const ooa_layout_mix*)((const uint8_t*)mixes.data + i * mixes.stride);
        CHECK(m->begin == i * tick && m->end == (i + 1) * tick && !m->extend && !m->fallback);
        CHECK(m->speakers.count == 2 && m->speakers.data);
        const uint8_t* bus = m->speakers.data;
        CHECK(((const ooa_speaker*)bus)->role == OOA_FRONT_LEFT);
        CHECK(((const ooa_speaker*)(bus + m->speakers.stride))->role == OOA_FRONT_RIGHT);
        const unsigned step = 2 * au + i, swap = step >= 1 && step <= 3;
        if (test->kind == smooth_rem && step == 3) {
            const ooa_mix_term* t = m->terms.data;
            CHECK(m->terms.count == 1 && t && t->signal_id == first_signal);
            CHECK(t->output == 0 && t->gain == mix_level(step));
            continue;
        }
        unsigned seen = 0;
        CHECK(m->terms.count == (bed ? 6u : 4u) && m->terms.data);
        for (unsigned j = 0; j < m->terms.count; ++j) {
            const ooa_mix_term* t = (const ooa_mix_term*)((const uint8_t*)m->terms.data + j * m->terms.stride);
            CHECK(t->signal_id >= first_signal && t->signal_id < first_signal + (bed ? 5u : 2u) && t->output < 2);
            const unsigned ch = (unsigned)(t->signal_id - first_signal), out = t->output ^ swap;
            const unsigned bit = 1u << (2 * ch + out);
            const double coefficient = bed ? channels[ch][out] : field[ch][out];
            CHECK(!(seen & bit) && coefficient != 0 && t->gain == coefficient * mix_level(step));
            seen |= bit;
        }
    }
}
#endif

#if OOA_ABI_MINOR >= 33
/* Type 6 has one row per signal. Type 7 keeps all five point identities
   even while slot zero is inactive. Only slot zero carries the shared row. */
static void point_mixes(const ooa_frame* frame, const ooa_frame_info* f, unsigned au, enum mix_kind rem) {
    enum { first = 1 + 256 * 7 };
    const int multi = rem != point_rem;
    const int smooth = multi ? rem == multipoint_smooth : au < 2;
    const double q = 23170.0 / 32768, p = 16423.0 / 32768;
    const double rows[][2] = {{1, -p}, {q, 1}};
    CHECK(f->element_count == (multi ? 5u : 2u) && f->update_count == 2 * f->element_count);
    unsigned seen = 0;
    for (unsigned i = 0; i < f->element_count; ++i) {
        ooa_element_view e = {.struct_size = sizeof(e)};
        CHECK(api.frame_element(frame, i, &e) == OOA_OK && e.kind == OOA_OBJECT);
        CHECK(e.element_id >= first && e.element_id < first + f->element_count);
        const unsigned slot = (unsigned)(e.element_id - first);
        const unsigned signal = first_signal + (multi ? 0 : slot);
        seen |= 1u << slot;
        CHECK(e.signal_count == 1 && e.signal_ids && e.signal_ids[0] == signal);
        CHECK(e.gain_smoothing == (smooth ? 0.9999 : 0) && !e.reset_gain_history);
        CHECK(e.layout_mixes.count == 2 && e.layout_mixes.data);
        for (unsigned j = 0; j < 2; ++j) {
            const unsigned step = 2 * au + j;
            const uint8_t* base = e.layout_mixes.data;
            const ooa_layout_mix* m = (const ooa_layout_mix*)(base + j * e.layout_mixes.stride);
            CHECK(m->begin == j * tick && m->end == (j + 1) * tick && !m->extend && !m->fallback);
            CHECK(m->speakers.count == (multi && step == 3 ? 5u : 2u) && m->speakers.data);
            if (slot && (multi || step == 3)) {
                CHECK(!m->terms.count);
                continue;
            }
            CHECK(m->terms.count == (step == 3 ? 1u : 2u) && m->terms.data);
            unsigned roles = 0;
            for (unsigned k = 0; k < m->terms.count; ++k) {
                const uint8_t* terms = m->terms.data;
                const ooa_mix_term* t = (const ooa_mix_term*)(terms + k * m->terms.stride);
                CHECK(t->signal_id == signal && t->output < m->speakers.count);
                const uint8_t* speakers = m->speakers.data;
                const unsigned role = ((const ooa_speaker*)(speakers + t->output * m->speakers.stride))->role;
                if (step == 3) {
                    CHECK(role == (multi ? OOA_CENTRE : OOA_FRONT_LEFT));
                    CHECK(t->gain == (multi ? -1 : 1) * mix_level(step));
                } else {
                    CHECK(role == OOA_FRONT_LEFT || role == OOA_FRONT_RIGHT);
                    const unsigned side = (role == OOA_FRONT_RIGHT) ^ (step == 1 || step == 2);
                    roles |= 1u << side;
                    CHECK(t->gain == (multi ? (side ? -q : q) : rows[slot][side]) * mix_level(step));
                }
            }
            if (step != 3) CHECK(roles == 3);
        }
    }
    CHECK(seen == (1u << f->element_count) - 1);
    unsigned updates = 0;
    for (unsigned i = 0; i < f->update_count; ++i) {
        ooa_update_view u = {.struct_size = sizeof(u)};
        CHECK(api.frame_update(frame, i, &u) == OOA_OK && u.kind == OOA_PHYSICAL_LINEAR);
        CHECK(u.absolute_time_known && (u.activation == OOA_UPDATE || u.activation == OOA_INITIAL));
        const unsigned period = u.activation == OOA_UPDATE, step = 2 * au + period;
        const unsigned slot = (unsigned)(u.element_id - first);
        CHECK(slot < f->element_count && u.begin_sample == start + step * tick);
        updates |= 1u << (2 * slot + period);
        const int inactive = multi && step >= 1 && step <= 3 && (slot == 0 || slot == 4);
        CHECK(u.first.gain == (inactive ? 0 : mix_level(step)));
        if (multi && step == 3 && slot == 3) CHECK(fabs(u.first.position.x + 0.5) < 1e-12);
    }
    CHECK(updates == (1u << f->update_count) - 1);
}
#endif

#if OOA_ABI_MINOR >= 34
/* The first and last ticks have zero spread. AU 1 inherits its first
   angles from the previous AU and changes them at the second tick. */
static void enhanced_points(const ooa_frame* frame, const ooa_frame_info* f, unsigned au, enum mix_kind kind) {
    const int spread = kind == enhanced_width || kind == enhanced_arc;
    const unsigned count = kind == enhanced_multi ? 3 : 1;
    CHECK(f->element_count == count && f->update_count == 2 * count);
    unsigned seen = 0;
    for (unsigned i = 0; i < count; ++i) {
        ooa_element_view e = {.struct_size = offsetof(ooa_element_view, point_controls)};
        CHECK(api.frame_element(frame, i, &e) == OOA_ABI_MISMATCH);
        e.struct_size = sizeof(e);
        CHECK(api.frame_element(frame, i, &e) == OOA_OK && e.kind == OOA_OBJECT);
        CHECK(e.signal_count == 1 && e.signal_ids && e.signal_ids[0] == first_signal);
        const uint64_t slot = e.element_id - (1 + 256 * 7);
        CHECK(slot < count);
        seen |= 1u << slot;
        const ooa_point_controls* p = e.point_controls;
        CHECK(p && p->struct_size >= sizeof(*p) && p->arc_cap == (kind == enhanced_arc));
        CHECK(e.layout_mixes.count == (kind == enhanced_rem ? 2u : 0u));
        if (spread) {
            const unsigned angles[][2] = {{0, 0}, {18, 24}, {18, 24}, {90, 60}, {360, 180}, {0, 0}};
            CHECK(p->snap_angle == 0 && !p->excluded.count);
            CHECK(p->spreads.data && p->spreads.count == (au == 1 ? 2u : 1u));
            for (unsigned j = 0; j < p->spreads.count; ++j) {
                const unsigned period = j + (au == 0), step = 2 * au + period;
                const uint8_t* base = p->spreads.data;
                const ooa_point_spread* s = (const ooa_point_spread*)(base + j * p->spreads.stride);
                CHECK(s->struct_size >= sizeof(*s) && s->begin == period * tick && s->end == (period + 1) * tick);
                CHECK(s->first == angles[step][0] && s->second == angles[step][1]);
            }
        } else {
            CHECK(p->snap_angle == 72 && !p->spreads.count);
            CHECK(p->excluded.count == 1 && p->excluded.data);
            CHECK(((const ooa_speaker*)p->excluded.data)->role == OOA_CENTRE);
        }
        /* The view retains the authored centre send alongside its exclusion. */
        for (unsigned j = 0; j < e.layout_mixes.count; ++j) {
            const uint8_t* base = e.layout_mixes.data;
            const ooa_layout_mix* m = (const ooa_layout_mix*)(base + j * e.layout_mixes.stride);
            CHECK(m->begin == j * tick && m->end == (j + 1) * tick);
            CHECK(m->terms.count == 2 && m->terms.data && m->speakers.count == 5 && m->speakers.data);
            unsigned targets = 0;
            for (unsigned t = 0; t < m->terms.count; ++t) {
                const uint8_t* terms = m->terms.data;
                const ooa_mix_term* term = (const ooa_mix_term*)(terms + t * m->terms.stride);
                CHECK(term->signal_id == first_signal && term->output < m->speakers.count);
                const uint8_t* speakers = m->speakers.data;
                const unsigned role = ((const ooa_speaker*)(speakers + term->output * m->speakers.stride))->role;
                CHECK(role == OOA_CENTRE || role == OOA_FRONT_LEFT);
                targets |= 1u << role;
                CHECK(term->gain == (role == OOA_CENTRE ? 23170 : -23170) / 32768.0);
            }
            CHECK(targets == ((1u << OOA_CENTRE) | (1u << OOA_FRONT_LEFT)));
        }
    }
    CHECK(seen == (1u << count) - 1);
}
#endif

#if OOA_ABI_MINOR >= 35
/* The screen stream uses the default programme. The radial stream
   explicitly selects object 7 with the existing DTS selection flag. */
static void geometry_frame(const ooa_frame* frame, unsigned au, uint64_t stream_epoch, uint32_t flags) {
    const int screen = !(flags & OOA_DTS_SELECT_OBJECTS);
    ooa_frame_info f = {.struct_size = sizeof(f)};
    CHECK(api.frame_info(frame, &f) == OOA_OK && f.scene_bound && f.epoch == stream_epoch);
    CHECK(f.access_unit == au && f.start_sample == start + au * 2 * tick && f.sample_count == 2 * tick);
    CHECK(f.element_count == 1 && f.signal_count == 1 && f.update_count == 2);
    ooa_dts_info d = {.struct_size = sizeof(d)};
    CHECK(api.dts_frame_info(frame, &d) == OOA_OK && d.active_ids[0] == (1u << 7));
    CHECK(d.uhd_presentation_index == (screen ? 0 : UINT32_MAX) && d.uhd_waveform_count == 1);
    ooa_element_view e = {.struct_size = offsetof(ooa_element_view, point_geometry)};
    CHECK(api.frame_element(frame, 0, &e) == OOA_ABI_MISMATCH);
    e.struct_size = sizeof(e);
    CHECK(api.frame_element(frame, 0, &e) == OOA_OK && e.kind == OOA_OBJECT && e.element_id == 1 + 256 * 7);
    CHECK(e.signal_count == 1 && e.signal_ids[0] == first_signal && e.point_controls && e.point_geometry);
    const ooa_point_geometry* g = e.point_geometry;
    CHECK(g->struct_size >= sizeof(*g) && g->screen_linked == (uint32_t)screen);
    CHECK(g->width_azimuth == (screen ? 80 : 0) && g->aspect_ratio == (screen ? 1.78 : 0));
    CHECK(e.point_controls->spreads.count == (!screen && au == 3));
    if (e.point_controls->spreads.count) {
        const ooa_point_spread* s = e.point_controls->spreads.data;
        CHECK(s && s->begin == 0 && s->end == tick && s->first == 60 && s->second == 30);
    }
    const double radius[][2] = {{0, 0}, {0.5, 0.5}, {0.5, 0.5}, {1, 1}, {2, 2}, {0.5, 2}, {5, 1}, {1, 1}};
    const int azimuth[] = {-30, 30, 30, 60, 0, 0, -120, 0};
    const int elevation[] = {0, 0, 0, 0, 30, 12, 0, 0};
    const double rad = 3.14159265358979323846 / 180;
    unsigned entries = 0;
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned step = 2 * au + i;
        if (!screen && (radius[step][0] != 1 || radius[step][1] != 1)) {
            CHECK(entries < g->radii.count && g->radii.data && g->radii.stride >= sizeof(ooa_point_radius));
            const uint8_t* base = g->radii.data;
            const ooa_point_radius* r = (const ooa_point_radius*)(base + entries * g->radii.stride);
            CHECK(r->struct_size >= sizeof(*r) && r->begin == i * tick && r->end == (i + 1) * tick);
            CHECK(r->radius == radius[step][0] && r->radius_aux == radius[step][1]);
            ++entries;
        }
        /* Direction stays on the unit sphere even at radius zero. */
        const double az = rad * (screen ? azimuth[step] : -30), el = rad * (screen ? elevation[step] : 0);
        ooa_update_view u = {.struct_size = sizeof(u)};
        CHECK(api.frame_update(frame, i, &u) == OOA_OK && u.element_id == e.element_id);
        CHECK(u.begin_sample == f.start_sample + i * tick && u.first.gain == 1);
        CHECK(fabs(u.first.position.x - sin(az) * cos(el)) < 1e-12);
        CHECK(fabs(u.first.position.y - cos(az) * cos(el)) < 1e-12 && fabs(u.first.position.z - sin(el)) < 1e-12);
    }
    CHECK(g->radii.count == entries);
    ooa_signal_view signal = {.struct_size = sizeof(signal)};
    CHECK(api.frame_signal(frame, 0, &signal) == OOA_OK && signal.signal_id == first_signal);
    CHECK(signal.samples && signal.sample_count == f.sample_count && signal.sample_stride == 1);
    for (unsigned i = 0; i < f.sample_count; ++i)
        CHECK(signal.samples[i] == mix_input(1, 0, au * f.sample_count + i));
}
#endif

static void mix_frame(const ooa_frame* frame, unsigned au, uint64_t stream_epoch, const struct mix_case* test) {
    enum { first_derived = 65537 + 256 * 7, samples = 2 * tick };
    const unsigned inputs = test->inputs, active = test->active;
    const int points_only = test->representation == 6;
    const unsigned components = points_only || !(active & (1u << 7)) ? 0 : test->roles ? inputs : inputs == 9 ? 9 : 4;
    const unsigned point = (active >> 11) & 1u;
    const unsigned available = test->roles || test->kind ? active : (1u << 7) | (1u << 11);
    ooa_dts_info dts = {.struct_size = sizeof(dts)};
    CHECK(api.dts_frame_info(frame, &dts) == OOA_OK && dts.profile == OOA_DTS_UHD_XLL);
    CHECK(dts.uhd_waveform_count == inputs && dts.available_ids[0] == available);
    CHECK(dts.active_ids[0] == active && dts.uhd_default_representation == test->representation);
#if OOA_ABI_MINOR >= 31
    if (api.abi_minor >= 31) CHECK(dts.uhd_default_channel_mask == test->channel_mask);
    if (!au && test->channel_mask) {
        ooa_dts_info old = {.struct_size = offsetof(ooa_dts_info, uhd_default_channel_mask),
                            .uhd_default_channel_mask = UINT32_MAX};
        CHECK(api.dts_frame_info(frame, &old) == OOA_OK && old.written_size == old.struct_size);
        CHECK(old.uhd_default_channel_mask == UINT32_MAX && old.uhd_waveform_count == inputs);
    }
#endif
    if (!au && test->representation) {
        /* ABI 1.29 callers get the full studio array, leaving the new field untouched. */
        ooa_dts_info prefix = {.struct_size = offsetof(ooa_dts_info, uhd_default_representation),
                               .uhd_default_representation = UINT32_MAX};
        CHECK(api.dts_frame_info(frame, &prefix) == OOA_OK && prefix.written_size == prefix.struct_size);
        CHECK(prefix.required_size >= prefix.struct_size + sizeof(prefix.uhd_default_representation));
        CHECK(prefix.uhd_default_representation == UINT32_MAX);
        CHECK(prefix.uhd_waveform_count == inputs && prefix.active_ids[0] == active);
    }
    ooa_frame_info f = {.struct_size = sizeof(f)};
    CHECK(api.frame_info(frame, &f) == OOA_OK && f.intent == OOA_COMPLETE_SCENE && f.scene_bound);
    CHECK(f.epoch == stream_epoch && f.access_unit == au && f.start_sample == start + au * samples);
    CHECK(f.sample_rate == 48000 && f.sample_count == samples && f.signal_count == inputs + components);
    for (unsigned i = 0; i < f.signal_count; ++i) {
        ooa_signal_view s = {.struct_size = sizeof(s)};
        CHECK(api.frame_signal(frame, i, &s) == OOA_OK && s.samples && s.sample_count == samples);
        CHECK(s.sample_stride == 1 && s.signal_id == (i < inputs ? first_signal + i : first_derived + i - inputs));
        for (unsigned j = 0; j < samples; ++j) {
            const unsigned index = au * samples + j;
            /* The Q15 products fit exactly in double up to the final float conversion. */
            const double expected = i < inputs ? mix_input(inputs, i, index) : mix_output(test, i - inputs, index);
            CHECK(s.samples[j] == (float)expected);
        }
    }
#if OOA_ABI_MINOR >= 34
    if (test->kind >= enhanced_snap) {
        enhanced_points(frame, &f, au, test->kind);
        return;
    }
#endif
#if OOA_ABI_MINOR >= 33
    if (points_only) {
        point_mixes(frame, &f, au, test->kind);
        return;
    }
#endif
    CHECK(f.element_count == (components != 0) + point && f.update_count == 2 * point);
    unsigned seen = 0;
    for (unsigned i = 0; i < f.element_count; ++i) {
        ooa_element_view e = {.struct_size = sizeof(e)};
        CHECK(api.frame_element(frame, i, &e) == OOA_OK && e.signal_ids);
        if (e.kind == OOA_OBJECT) {
            CHECK(e.element_id == 1 + 256 * 11 && e.signal_count == 1 && e.signal_ids[0] == first_signal);
            seen |= 1u << 11;
            continue;
        }
        CHECK(e.element_id == 1 + 256 * 7 && e.signal_count == components && !e.iamf_gains.count);
        seen |= 1u << 7;
        for (unsigned ch = 0; ch < components; ++ch) CHECK(e.signal_ids[ch] == first_derived + ch);
#if OOA_ABI_MINOR >= 31
        if (test->kind != no_rem) {
            /* AU 1 inherits lambda 31 and AU 2 explicitly switches it off. */
            CHECK(e.gain_smoothing == (test->kind == smooth_rem && au < 2 ? 0.9999 : 0.0));
            CHECK(!e.reset_gain_history);
            stereo_exception(e.layout_mixes, au, test);
            e.struct_size = offsetof(ooa_element_view, layout_mixes);
            CHECK(api.frame_element(frame, i, &e) == OOA_ABI_MISMATCH);
        } else CHECK(!e.layout_mixes.count);
        if (test->roles) {
            CHECK(e.kind == OOA_DIRECT_SPEAKERS && e.speakers.count == inputs && e.speakers.data);
            for (unsigned ch = 0; ch < inputs; ++ch) {
                const uint8_t* ptr = (const uint8_t*)e.speakers.data + ch * e.speakers.stride;
                CHECK(((const ooa_speaker*)ptr)->role == test->roles[ch]);
            }
            continue;
        }
#endif
        CHECK(e.kind == OOA_HOA && e.hoa_normalization == OOA_HOA_SN3D && e.hoa_components.count == components);
        CHECK(e.hoa_components.data && e.hoa_components.stride >= sizeof(ooa_hoa_component));
        for (unsigned acn = 0; acn < components; ++acn) {
            const ooa_hoa_component* c = (const ooa_hoa_component*)
                ((const unsigned char*)e.hoa_components.data + acn * e.hoa_components.stride);
            const unsigned order = (unsigned)sqrt(acn);
            CHECK(c->struct_size >= sizeof(*c) && c->struct_size <= e.hoa_components.stride);
            CHECK(c->order == order);
            CHECK(c->degree == (int)acn - (int)(order * (order + 1)));
        }
    }
    CHECK(seen == active);
    for (unsigned i = 0; i < f.update_count; ++i) {
        ooa_update_view u = {.struct_size = sizeof(u)};
        CHECK(api.frame_update(frame, i, &u) == OOA_OK && u.element_id == 1 + 256 * 11);
        CHECK(u.absolute_time_known && u.begin_sample == f.start_sample + i * tick);
        endpoint(u.first, 1, crossing, 0);
    }
}

static void general_mixes(const char* dir, uint8_t* data) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_DTS_UHD_OBJECTS,
                                  .required_flags = OOA_DTS_UHD_HOA};
    ooa_capability_info cap = {.struct_size = sizeof(cap)};
    ooa_dts_config cfg = {.struct_size = sizeof(cfg), .input_mode = OOA_BYTE_STREAM, .epoch = epoch,
        .presentation = OOA_DTS_UHD_OBJECTS, .required_flags = OOA_DTS_UHD_HOA, .start_sample = start,
        .source_byte_offset = origin, .object_ids = {11, 7}};
    ooa_dts_reader* reader = NULL;
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader); /* Query only. */
    if (api.abi_minor < 30) {
        CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.query_capability(&query, &cap) == OOA_OK && cap.supported);
    query.feature = OOA_CAP_DTS_DECODE;
    CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
    query.feature = OOA_CAP_DTS_UHD_OBJECTS;
    query.required_flags |= OOA_DTS_SELECT_OBJECTS | OOA_SCENE_CLONEABLE;
    CHECK(api.query_capability(&query, &cap) == OOA_OK && cap.supported);

    /* Select the point sharing raw input A alone, then together with the
       sound field. The point keeps the unscaled signal in both cases. */
    enum { field = 1u << 7, point = 1u << 11 };
#if OOA_ABI_MINOR >= 31
    cfg.required_flags = OOA_DTS_UHD_REM;
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    query.required_flags |= OOA_DTS_UHD_BED_MASK_ORDER | OOA_DTS_UHD_REM;
    if (api.abi_minor < 31) {
        CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
        cfg.required_flags = OOA_DTS_UHD_BED_MASK_ORDER;
        CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    } else CHECK(api.query_capability(&query, &cap) == OOA_OK && cap.supported);
#if OOA_ABI_MINOR >= 32
    cfg.required_flags = OOA_LAYOUT_MIX_SMOOTHING;
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    query.required_flags |= OOA_LAYOUT_MIX_SMOOTHING;
    if (api.abi_minor < 32) CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
    else CHECK(api.query_capability(&query, &cap) == OOA_OK && cap.supported);
    query.required_flags = OOA_LAYOUT_MIX_SMOOTHING;
    query.feature = OOA_CAP_DTS_DECODE;
    CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
#endif
#if OOA_ABI_MINOR >= 33
    cfg.required_flags = OOA_POINT_LAYOUT_MIXES;
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    query.required_flags = OOA_POINT_LAYOUT_MIXES;
    CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
    query.feature = OOA_CAP_DTS_UHD_OBJECTS;
    query.required_flags |= OOA_DTS_UHD_REM | OOA_LAYOUT_MIX_SMOOTHING | OOA_SCENE_CLONEABLE;
    if (api.abi_minor < 33) CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
    else CHECK(api.query_capability(&query, &cap) == OOA_OK && cap.supported);
#endif
    const unsigned mono[] = {OOA_CENTRE}, stereo[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT};
    const unsigned five[] = {OOA_CENTRE, OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT, OOA_LFE};
    const unsigned seven[] = {OOA_CENTRE, OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_LFE,
                              OOA_REAR_LEFT, OOA_REAR_RIGHT, OOA_SIDE_LEFT, OOA_SIDE_RIGHT};
#endif
    const struct mix_case cases[] = {
        {"hoa.dtsuhd", 4, 0, field, 4, NULL, 0, no_rem}, {"hoa-order2.dtsuhd", 9, 0, field, 4, NULL, 0, no_rem},
        {"hoa-mixed.dtsuhd", 4, 0, field | point, 7, NULL, 0, no_rem},
        {"hoa-matrix.dtsuhd", 2, 0, field, 4, NULL, 0, no_rem},
        {"hoa-matrix.dtsuhd", 2, 1, point, 0, NULL, 0, no_rem},
        {"hoa-matrix.dtsuhd", 2, 2, field | point, 0, NULL, 0, no_rem},
#if OOA_ABI_MINOR >= 31
        {"bed-10.dtsuhd", 1, 0, field, 0, mono, 1, no_rem}, {"bed-20.dtsuhd", 2, 0, field, 0, stereo, 6, no_rem},
        {"bed.dtsuhd", 6, 0, field, 0, five, 0x3f, no_rem}, {"bed-71.dtsuhd", 8, 0, field, 0, seven, 0x7a7, no_rem},
        {"bed-mixed.dtsuhd", 6, 0, field | point, 7, five, 0, no_rem},
        {"bed-rem.dtsuhd", 6, 0, field, 0, five, 0x3f, stereo_rem},
        {"hoa-rem.dtsuhd", 2, 0, field, 4, NULL, 0, stereo_rem},
#endif
#if OOA_ABI_MINOR >= 32
        {"bed-smooth.dtsuhd", 6, 0, field, 0, five, 0x3f, smooth_rem},
        {"hoa-smooth.dtsuhd", 2, 0, field, 4, NULL, 0, smooth_rem},
#endif
#if OOA_ABI_MINOR >= 33
        {"point-rem.dtsuhd", 2, 0, field, 6, NULL, 0, point_rem},
        {"multipoint-rem.dtsuhd", 1, 0, field, 6, NULL, 0, multipoint_rem},
        {"multipoint-rem-smooth.dtsuhd", 1, 0, field, 6, NULL, 0, multipoint_smooth},
#endif
#if OOA_ABI_MINOR >= 34
        {"enhanced-snap.dtsuhd", 1, 0, field, 6, NULL, 0, enhanced_snap},
        {"enhanced-multi.dtsuhd", 1, 0, field, 6, NULL, 0, enhanced_multi},
        {"enhanced-width.dtsuhd", 1, 0, field, 6, NULL, 0, enhanced_width},
        {"enhanced-arc.dtsuhd", 1, 0, field, 6, NULL, 0, enhanced_arc},
        {"enhanced-rem.dtsuhd", 1, 0, field, 6, NULL, 0, enhanced_rem},
#endif
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (api.abi_minor < 31 && (cases[i].roles || cases[i].kind)) continue;
        if (api.abi_minor < 32 && cases[i].kind == smooth_rem) continue;
        if (api.abi_minor < 33 && cases[i].representation == 6) continue;
        if (api.abi_minor < 34 && cases[i].kind >= enhanced_snap) continue;
        const uint32_t size = load(dir, cases[i].name, data);
        cfg.object_count = cases[i].selected;
        cfg.required_flags = cfg.object_count ? OOA_DTS_SELECT_OBJECTS : 0;
#if OOA_ABI_MINOR >= 31
        if (cases[i].roles && cases[i].inputs > 1) {
            reader = create(OOA_BYTE_STREAM);
            ooa_frame* out = NULL;
            uint32_t consumed;
            CHECK(api.dts_push(reader, data, size, &consumed, &out) == OOA_UNSUPPORTED && !out);
            api.dts_destroy(reader);
            cfg.required_flags |= OOA_DTS_UHD_BED_MASK_ORDER;
        }
#endif
        CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
        ooa_frame* frames[3] = {0};
        uint32_t offset = 0, used;
        for (unsigned au = 0; au < 3; ++au) {
            if (au == 1) {
                ooa_dts_reader* copy = NULL;
                CHECK(api.dts_clone(reader, epoch + 1, &copy) == OOA_OK && copy);
                api.dts_destroy(reader);
                reader = copy;
            }
            CHECK(api.dts_push(reader, data + offset, size - offset, &used, &frames[au]) == OOA_OK && frames[au]);
            CHECK(used && used <= size - offset);
            offset += used;
        }
        ooa_frame* first = NULL;
        CHECK(offset == size && api.dts_finish(reader, &first) == OOA_END && !first);
        CHECK(api.dts_reset(reader, epoch + 2, start, origin) == OOA_OK);
        CHECK(api.dts_push(reader, data, size, &used, &first) == OOA_OK && first);
        api.dts_destroy(reader);
        for (unsigned au = 0; au < 3; ++au) {
            mix_frame(frames[au], au, epoch + (au != 0), &cases[i]);
            api.frame_release(frames[au]);
        }
        mix_frame(first, 0, epoch + 2, &cases[i]);
        api.frame_release(first);
    }
}
#endif

#if OOA_ABI_MINOR >= 29
static void studio_frame(const ooa_frame* frame, unsigned au, unsigned ap, int by_id) {
    const unsigned id = ap == 2 ? 9 : 7;
    const unsigned channel = ap == 2;
    ooa_dts_info dts = {.struct_size = sizeof(dts)};
    CHECK(api.dts_frame_info(frame, &dts) == OOA_OK);
    CHECK(dts.written_size >= offsetof(ooa_dts_info, uhd_studios) + sizeof(dts.uhd_studios));
    CHECK(dts.uhd_presentation_count == 3 && dts.uhd_selectable_mask == 7 && dts.uhd_waveform_count == 2);
    CHECK(dts.uhd_presentation_index == (by_id ? UINT32_MAX : ap) && dts.uhd_presentation_mask == (1u << ap));
    CHECK(dts.active_ids[0] == (1u << id) && !dts.uhd_scale_mask);
    for (unsigned i = 0; i < 32; ++i) {
        const ooa_dts_uhd_studio studio = dts.uhd_studios[i];
        if (ap == 2 && i == ap)
            CHECK(studio.radius_m == 8 && studio.horizontal_angle_deg == 50 && studio.aspect_ratio == 1);
        else
            CHECK(!studio.radius_m && !studio.horizontal_angle_deg && !studio.aspect_ratio);
    }

    ooa_frame_info f = {.struct_size = sizeof(f)};
    CHECK(api.frame_info(frame, &f) == OOA_OK && f.access_unit == au && f.start_sample == start + au * tick);
    CHECK(f.epoch == epoch + (au != 0) && f.scene_bound);
    CHECK(f.sample_count == tick && f.element_count == 1 && f.update_count == 1 && !f.output_gains.count);
    CHECK(f.signal_count == (by_id ? 2u : 1u));
    if (by_id) waveforms(frame, au * tick, tick);
    else CHECK(waveform_at(frame, 0, au * tick, tick) == channel);
    ooa_element_view e = {.struct_size = sizeof(e)};
    CHECK(api.frame_element(frame, 0, &e) == OOA_OK && e.element_id == 1 + 256 * id);
    CHECK(e.signal_count == 1 && e.signal_ids && e.signal_ids[0] == first_signal + channel);
    ooa_update_view u = {.struct_size = sizeof(u)};
    CHECK(api.frame_update(frame, 0, &u) == OOA_OK && u.element_id == e.element_id);
    CHECK(fabs(u.first.position.x - (channel ? -0.5 : 0.0)) < 1e-12);
    CHECK(fabs(u.first.position.y - (channel ? 0.8660254037844386 : 1.0)) < 1e-12);
    CHECK(u.first.position.z == 0 && u.first.gain == 1);
}

static void studios(const char* dir, uint8_t* data) {
    _Static_assert(sizeof(ooa_dts_uhd_studio) == 3 && offsetof(ooa_dts_uhd_studio, radius_m) == 0 &&
                   offsetof(ooa_dts_uhd_studio, horizontal_angle_deg) == 1 &&
                   offsetof(ooa_dts_uhd_studio, aspect_ratio) == 2, "ABI 1.29 studio triplet");
    const uint32_t size = load(dir, "late.dtsuhd", data);
    for (unsigned mode = 0; mode < 4; ++mode) {
        const unsigned ap = mode % 2 ? 2 : 0;
        const int by_id = mode >= 2;
        const ooa_dts_config cfg = {.struct_size = sizeof(cfg), .presentation = OOA_DTS_UHD_OBJECTS,
            .input_mode = OOA_BYTE_STREAM, .start_sample = start, .epoch = epoch,
            .required_flags = by_id ? OOA_DTS_SELECT_OBJECTS : OOA_DTS_SELECT_UHD_PRESENTATION,
            .uhd_presentation = ap, .object_count = by_id, .object_ids = {ap == 2 ? 9 : 7}};
        ooa_dts_reader* reader = NULL;
        CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
        uint32_t offset = 0;
        ooa_frame *frame = NULL, *sync = NULL;
        for (unsigned au = 0; au < 6; ++au) {
            uint32_t used;
            CHECK(api.dts_push(reader, data + offset, size - offset, &used, &frame) == OOA_OK && frame);
            CHECK(used && used <= size - offset);
            offset += used;
            if (!au) {
                sync = frame;
                ooa_dts_reader* copy = NULL;
                CHECK(api.dts_clone(reader, epoch + 1, &copy) == OOA_OK && copy);
                api.dts_destroy(reader);
                reader = copy;
            } else {
                studio_frame(frame, au, ap, by_id);
                api.frame_release(frame);
            }
        }
        CHECK(offset == size && api.dts_finish(reader, &frame) == OOA_END && !frame);
        api.dts_destroy(reader);
        studio_frame(sync, 0, ap, by_id);
        if (ap == 2 && !by_id) {
            /* The 1.28 prefix remains usable. Even space for 31 entries
               leaves the caller's entire studio array untouched. */
            const size_t prefix = offsetof(ooa_dts_info, uhd_studios);
            const size_t end = prefix + sizeof(((ooa_dts_info*)0)->uhd_studios);
            for (size_t n = prefix; n < end; ++n) {
                ooa_dts_info view;
                memset(&view, 0xcc, sizeof(view));
                view.struct_size = (uint32_t)n;
                CHECK(api.dts_frame_info(sync, &view) == OOA_OK && view.written_size == prefix);
                CHECK(view.required_size >= end && view.uhd_presentation_index == 2 && view.uhd_waveform_count == 2);
                for (size_t i = prefix; i < sizeof(view); ++i) CHECK(((const uint8_t*)&view)[i] == 0xcc);
            }
        }
        api.frame_release(sync);
    }
}

static void growing_frame(const ooa_frame* frame, unsigned au, uint64_t stream_epoch, uint32_t flags) {
    const unsigned active[] = {7, 31, 31, 127, 13, 13, 127, 127};
    const int degrees[] = {-30, 0, 30, -110, 110, -30, 30};
    const unsigned count = au ? 7 : 5;
    const unsigned first = 1 + 256 * 7;
    ooa_frame_info f = {.struct_size = sizeof(f)};
    CHECK(api.frame_info(frame, &f) == OOA_OK && f.scene_bound && f.signal_count == 2);
    CHECK(f.epoch == stream_epoch && f.access_unit == au && f.start_sample == start + au * 2 * tick);
    CHECK(f.sample_rate == 48000 && f.sample_count == 2 * tick && f.element_count == count);
    CHECK(f.update_count == 2 * count);
    waveforms(frame, au * 2 * tick, 2 * tick);
    unsigned elements = 0, steps[2] = {0};
    for (unsigned i = 0; i < count; ++i) {
        ooa_element_view e = {.struct_size = sizeof(e)};
        CHECK(api.frame_element(frame, i, &e) == OOA_OK && e.kind == OOA_OBJECT);
        CHECK(e.element_id >= first && e.element_id < first + count);
        CHECK(e.signal_count == 1 && e.signal_ids && e.signal_ids[0] == first_signal + 1);
        CHECK(e.gain_smoothing == 0.9978);
        const unsigned slot = (unsigned)(e.element_id - first);
        const unsigned born = (au == 0 && slot >= 3) || (au == 1 && slot >= 5);
        CHECK(e.reset_gain_history == born);
        e.struct_size = offsetof(ooa_element_view, reset_gain_history);
        CHECK(api.frame_element(frame, i, &e) == (born ? OOA_ABI_MISMATCH : OOA_OK));
        elements |= 1u << slot;
    }
    CHECK(elements == (1u << count) - 1);
    for (unsigned i = 0; i < f.update_count; ++i) {
        ooa_update_view u = {.struct_size = sizeof(u)};
        CHECK(api.frame_update(frame, i, &u) == OOA_OK && u.kind == OOA_PHYSICAL_LINEAR);
        CHECK(u.element_id >= first && u.element_id < first + count);
        const unsigned slot = (unsigned)(u.element_id - first);
        const unsigned step = u.activation == OOA_UPDATE;
        CHECK(step || u.activation == OOA_INITIAL);
        CHECK(u.absolute_time_known && u.begin_sample == f.start_sample + step * tick && u.end_sample == u.begin_sample);
        steps[step] |= 1u << slot;
        /* A new slot starts the AU silent at its first known direction.
           Shrinkage keeps that direction available for the later return. */
        const int angle = slot >= 3 && (flags & OOA_DTS_UHD_NEW_POINT_DEFAULTS) ? 0 : degrees[slot];
        const double azimuth = (au == 3 ? -angle : angle) * 3.14159265358979323846 / 180;
        const double target = (active[2 * au + step] & (1u << slot)) ? 23170.0 / 32768 : 0;
        CHECK(fabs(u.first.position.x - sin(azimuth)) < 1e-12 && fabs(u.first.position.y - cos(azimuth)) < 1e-12);
        CHECK(u.first.position.z == 0 && u.first.gain == target && u.last.gain == target);
        CHECK(u.last.position.x == u.first.position.x && u.last.position.y == u.first.position.y && u.last.position.z == 0);
    }
    CHECK(steps[0] == elements && steps[1] == elements);
}

static void new_points(const char* dir, uint8_t* data) {
    const uint32_t defaults = OOA_DTS_UHD_NEW_POINT_DEFAULTS, initial = OOA_DTS_UHD_NEW_POINT_START;
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_DTS_UHD_OBJECTS};
    ooa_capability_info cap = {.struct_size = sizeof(cap)};
    ooa_dts_config cfg = {.struct_size = sizeof(cfg), .presentation = OOA_DTS_UHD_OBJECTS};
    ooa_dts_reader* reader = NULL;
    query.required_flags = cfg.required_flags = defaults | initial;
    CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    cfg.required_flags = OOA_FRAME_RESET_GAIN_HISTORY;
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t policy = i ? initial : defaults;
        if (api.abi_minor < 29) {
            query.required_flags = cfg.required_flags = policy;
            CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
            CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
            continue;
        }
        const uint32_t size = load(dir, i ? "new-points-start.dtsuhd" : "new-points-defaults.dtsuhd", data);
        reader = create(OOA_BYTE_STREAM);
        ooa_frame* frame = NULL;
        uint32_t used;
        CHECK(api.dts_push(reader, data, size, &used, &frame) == OOA_UNSUPPORTED && !frame);
        ooa_diagnostic d = {.struct_size = sizeof(d)};
        CHECK(api.dts_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_CARRIER && d.au_known && !d.access_unit);
        api.dts_destroy(reader);

        /* In these two vectors, the opposite convention misaligns the
           remaining indices within the first AU. */
        const uint32_t first = used;
        CHECK(first && first < size);
        cfg.required_flags = i ? defaults : initial;
        CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
        CHECK(api.dts_push(reader, data, first, &used, &frame) == OOA_CORRUPT && !frame && used == first);
        api.dts_destroy(reader);
        indexed_stream(data, size, policy, 4, growing_frame);
        indexed_stream(data, size, policy | OOA_DTS_SELECT_OBJECTS | OOA_DTS_UHD_INDEX_COUNT |
                       OOA_DTS_UHD_SCALE_TABLE_25, 4, growing_frame);
    }
}
#endif

#if OOA_ABI_MINOR >= 27
/* Each sync AU and its predictive successor share one mask. The two
   original waveforms restart at every sync, independent of output gain. */
static void scale_frame(const ooa_frame* frame, unsigned au, uint64_t stream_epoch, uint32_t flags) {
    const unsigned mask = 15 - au / 2;
    const uint32_t mode = flags & (OOA_DTS_UHD_SCALE_TABLE_25 | OOA_DTS_UHD_SCALE_TEXT_19);
    const int reference = mode == OOA_DTS_UHD_SCALE_TABLE_25 ? 25 : 19;
    const unsigned elements = (flags & OOA_DTS_SELECT_OBJECTS) ? 1 : 2;
    ooa_frame_info info = {.struct_size = sizeof(info)};
    ooa_dts_info dts = {.struct_size = sizeof(dts)};
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.epoch == stream_epoch && info.access_unit == au);
    CHECK(info.written_size >= offsetof(ooa_frame_info, output_gains) + sizeof(info.output_gains));
    CHECK(info.start_sample == start + au * tick && info.sample_count == tick && info.signal_count == 2);
    CHECK(info.element_count == elements && info.update_count == elements);
    waveforms(frame, (au % 2) * tick, tick);
    for (unsigned i = 0; i < elements; ++i) {
        ooa_update_view u = {.struct_size = sizeof(u)};
        CHECK(api.frame_update(frame, i, &u) == OOA_OK);
        const unsigned channel = channel_of(u.element_id);
        if (elements == 1) CHECK(channel == 1);
        endpoint(u.first, channel, surrounds, 0);
        endpoint(u.last, channel, surrounds, 0);
    }

    CHECK(api.dts_frame_info(frame, &dts) == OOA_OK && dts.uhd_scale_mask == mask);
    CHECK(dts.written_size >= offsetof(ooa_dts_info, uhd_scale_codes) + sizeof(dts.uhd_scale_codes));
    CHECK(dts.uhd_scale_mode == (mask ? mode : 0));
    const ooa_array gains = info.output_gains;
    CHECK(gains.count == (mask ? 4u : 0u));
    if (mask) CHECK(gains.data && gains.stride >= sizeof(ooa_output_gain));
    const unsigned channels[] = {2, 5, 7, 11};
    const int codes[] = {31, 25, 0, 19};
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(dts.uhd_scale_codes[i] == (mask & (1u << i) ? (unsigned)codes[i] : 0u));
        if (!mask) continue;
        ooa_output_gain item;
        memcpy(&item, (const uint8_t*)gains.data + i * gains.stride, sizeof(item));
        CHECK(item.struct_size >= sizeof(item) && item.struct_size <= gains.stride);
        CHECK(item.full_band_channels == channels[i]);
        unsigned source = i;
        while (source < 4 && !(mask & (1u << source))) ++source;
        const int db = source == 4 ? 0 : codes[source] - reference;
        CHECK(fabs(20.0 * log10(item.gain) - db) < 1e-10);
    }

    /* Old views remain usable only when they describe all output controls. */
    info.struct_size = offsetof(ooa_frame_info, output_gains);
    dts.struct_size = offsetof(ooa_dts_info, uhd_scale_mode);
    const ooa_status expected = mask ? OOA_ABI_MISMATCH : OOA_OK;
    CHECK(api.frame_info(frame, &info) == expected);
    CHECK(api.dts_frame_info(frame, &dts) == expected);
    info.struct_size = sizeof(info) - 1;
    dts.struct_size = offsetof(ooa_dts_info, uhd_scale_codes) + sizeof(dts.uhd_scale_codes) - 1;
    CHECK(api.frame_info(frame, &info) == expected);
    CHECK(api.dts_frame_info(frame, &dts) == expected);
}

static void scales(const char* dir, uint8_t* data) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_DTS_UHD_OBJECTS};
    ooa_capability_info cap = {.struct_size = sizeof(cap)};
    ooa_dts_config cfg = {.struct_size = sizeof(cfg), .input_mode = OOA_BYTE_STREAM, .epoch = epoch,
                          .presentation = OOA_DTS_UHD_OBJECTS, .start_sample = start, .object_ids = {7}};
    ooa_dts_reader* reader = NULL;
    const uint32_t both = OOA_DTS_UHD_SCALE_TABLE_25 | OOA_DTS_UHD_SCALE_TEXT_19;
    query.required_flags = cfg.required_flags = both;
    CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    if (api.abi_minor < 27) {
        query.required_flags = cfg.required_flags = OOA_DTS_UHD_SCALE_TABLE_25;
        CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
        CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
        return;
    }
    query.required_flags = OOA_FRAME_OUTPUT_GAINS; /* Renderer capability only. */
    CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);

    const uint32_t size = load(dir, "scales.dtsuhd", data);
    ooa_frame* frame = NULL;
    uint32_t used;
    reader = create(OOA_BYTE_STREAM);
    CHECK(api.dts_push(reader, data, size, &used, &frame) == OOA_UNSUPPORTED && !frame);
    if (api.abi_minor >= 39) {
        /* The same unresolved scale must also fail during preroll. */
        CHECK(api.dts_reset(reader, epoch, start, origin) == OOA_OK);
        CHECK(api.dts_preroll(reader, data, used) == OOA_UNSUPPORTED);
        ooa_diagnostic d = {.struct_size = sizeof(d)};
        CHECK(api.dts_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_CARRIER);
        CHECK(d.epoch == epoch && !d.au_known && !d.byte_known && !d.sample_known);
    }
    api.dts_destroy(reader);
    const uint32_t modes[] = {OOA_DTS_UHD_SCALE_TABLE_25, OOA_DTS_UHD_SCALE_TEXT_19,
                              OOA_DTS_UHD_SCALE_TABLE_25 | OOA_DTS_SELECT_OBJECTS | OOA_DTS_UHD_INDEX_COUNT};
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        query.required_flags = modes[i] | OOA_SCENE_CLONEABLE;
        CHECK(api.query_capability(&query, &cap) == OOA_OK && cap.supported);
        cfg.required_flags = modes[i];
        cfg.object_count = (modes[i] & OOA_DTS_SELECT_OBJECTS) != 0;
        CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
        uint32_t offset = 0;
        ooa_frame* first = NULL;
        for (unsigned au = 0; au < 32; ++au) {
            CHECK(api.dts_push(reader, data + offset, size - offset, &used, &frame) == OOA_OK && frame);
            CHECK(used && used <= size - offset);
            offset += used;
            if (!au) {
                first = frame;
                ooa_dts_reader* copy = NULL;
                CHECK(api.dts_clone(reader, epoch + 1, &copy) == OOA_OK && copy);
                api.dts_destroy(reader);
                reader = copy;
            } else {
                scale_frame(frame, au, epoch + 1, modes[i]);
                api.frame_release(frame);
            }
        }
        CHECK(offset == size && api.dts_finish(reader, &frame) == OOA_END && !frame);
        /* The first frame still owns the complete table after the last AU cleared it. */
        scale_frame(first, 0, epoch, modes[i]);
        api.frame_release(first);
        CHECK(api.dts_reset(reader, epoch + 2, start, origin) == OOA_OK);
        CHECK(api.dts_push(reader, data, size, &used, &frame) == OOA_OK && frame);
        api.dts_destroy(reader);
        scale_frame(frame, 0, epoch + 2, modes[i]);
        api.frame_release(frame);
    }
}
#endif

#if OOA_ABI_MINOR >= 28
/* AP0 contains two directions of the same waveform. AP1 requests one
   direction per AU and adds its own centre. AP2 needs only waveform 1. */
static void presentation_frame(const ooa_frame* frame, unsigned au, uint64_t stream_epoch,
                               uint32_t ap, int scaled) {
    enum { left = 1u << 7, right = 1u << 11, centre = 1u << 15, surround = 1u << 21 };
    const unsigned component = scaled ? centre : left;
    const unsigned available = ap == 2 ? surround : left | right | centre | (ap == 1 ? 0 : surround);
    const unsigned active = ap == 1 ? centre | (au % 2 ? right : left) :
                            ap == 2 ? surround : component | surround;
    const unsigned selected = ap == 1 ? 3u : ap == 2 ? 4u : scaled ? 6u : 5u;
    ooa_dts_info dts = {.struct_size = sizeof(dts)};
    CHECK(api.dts_frame_info(frame, &dts) == OOA_OK && dts.profile == OOA_DTS_UHD_XLL);
    CHECK(dts.written_size >= offsetof(ooa_dts_info, uhd_waveform_count) + sizeof(dts.uhd_waveform_count));
    CHECK(dts.uhd_presentation_count == 3 && dts.uhd_selectable_mask == 6 && dts.uhd_waveform_count == 2);
    CHECK(dts.uhd_presentation_index == ap && dts.uhd_presentation_mask == selected);
    CHECK(dts.available_ids[0] == available && dts.active_ids[0] == active);
#if OOA_ABI_MINOR >= 36
    if (api.abi_minor >= 36) {
        /* A skipped presentation supplies catalogue IDs but no decoded properties. */
        const unsigned ids_by_ap[] = {left | right, centre, surround};
        unsigned decoded = 0;
        for (unsigned i = 0; i < dts.uhd_objects.count; ++i) {
            const ooa_dts_uhd_object* o = object_at(dts.uhd_objects, i);
            CHECK(o->presentation_index < 3 && o->object_id < 32);
            const unsigned bit = 1u << o->object_id;
            CHECK((ids_by_ap[o->presentation_index] & bit) && !(decoded & bit));
            decoded |= bit;
        }
        for (unsigned i = 0; i < 3; ++i)
            CHECK((decoded & ids_by_ap[i]) == ((selected & (1u << i)) ? ids_by_ap[i] : 0));
    }
#endif
#if OOA_ABI_MINOR >= 30
    /* AP1 is the default selectable programme, including an explicit ordinal 0. */
    if (api.abi_minor >= 30) CHECK(dts.uhd_default_representation == (ap == 1 ? 6u : 0u));
#endif

    ooa_frame_info info = {.struct_size = sizeof(info)};
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.intent == OOA_COMPLETE_SCENE && info.scene_bound);
    CHECK(info.epoch == stream_epoch && info.access_unit == au && info.start_sample == start + au * tick);
    CHECK(info.sample_rate == 48000 && info.sample_count == tick && info.signal_count == (ap == 2 ? 1u : 2u));
    CHECK(info.element_count == info.signal_count && info.update_count == info.element_count);
    if (ap == 2) CHECK(waveform_at(frame, 0, au * tick, tick) == 1);
    else waveforms(frame, au * tick, tick);
    unsigned seen = 0;
    for (unsigned i = 0; i < info.element_count; ++i) {
        ooa_element_view e = {.struct_size = sizeof(e)};
        CHECK(api.frame_element(frame, i, &e) == OOA_OK && e.kind == OOA_OBJECT);
        const uint64_t id = e.element_id >> 8;
        CHECK(id < 32 && e.element_id == 1 + 256 * id && (active & (1u << id)));
        seen |= 1u << id;
        const unsigned wave = id == 15 ? 0 : 1;
        CHECK(e.signal_count == 1 && e.signal_ids && e.signal_ids[0] == first_signal + wave);
        ooa_update_view u = {.struct_size = sizeof(u)};
        CHECK(api.frame_update(frame, i, &u) == OOA_OK && u.element_id == e.element_id);
        const double az = (id == 7 ? -30 : id == 11 ? 30 : id == 15 ? 0 : 110) * 3.14159265358979323846 / 180;
        CHECK(fabs(u.first.position.x - sin(az)) < 1e-12 && fabs(u.first.position.y - cos(az)) < 1e-12);
        CHECK(u.first.position.z == 0 && u.first.gain == 1);
    }
    CHECK(seen == active);
    if (scaled) {
        /* In the explicit 15+21 mix, AP2 supplies the highest indexed table. */
        CHECK(dts.uhd_scale_mask == 8 && dts.uhd_scale_codes[3] == (ap == 1 ? 25u : 19u));
        CHECK(info.output_gains.count == 4 && info.output_gains.data);
        const ooa_output_gain* first = info.output_gains.data;
        CHECK(fabs(20.0 * log10(first->gain) - (ap == 1 ? 0 : -6)) < 1e-10);
    } else CHECK(!dts.uhd_scale_mask && !info.output_gains.count);
    dts.struct_size = offsetof(ooa_dts_info, uhd_presentation_count);
    CHECK(api.dts_frame_info(frame, &dts) == OOA_ABI_MISMATCH);
    dts.struct_size = offsetof(ooa_dts_info, uhd_waveform_count) + sizeof(dts.uhd_waveform_count) - 1;
    CHECK(api.dts_frame_info(frame, &dts) == OOA_ABI_MISMATCH);
}

/* Dynamic IDs 7 and 11 move across chunk boundaries. The other modes
   select late ID 41 alone or with static ID 16, both at the centre. */
static void parts_frame(const ooa_frame* frame, unsigned au, uint64_t stream_epoch, unsigned selection,
                        uint32_t offset, uint32_t bytes) {
    const uint64_t moving = (1u << 7) | (1u << 11);
    const uint64_t late = au ? UINT64_C(1) << 41 : 0;
    const uint64_t available = moving | (UINT64_C(0xffffff) << 16) | late;
    const uint64_t active = selection ? late | (selection == 2 ? 1u << 16 : 0) : moving;
    ooa_dts_info dts = {.struct_size = sizeof(dts)};
    CHECK(api.dts_frame_info(frame, &dts) == OOA_OK && dts.access_unit_bytes == bytes);
    CHECK(dts.uhd_presentation_count == 1 && dts.uhd_waveform_count == 2);
    CHECK(dts.uhd_presentation_index == (selection ? UINT32_MAX : 0));
    CHECK(dts.uhd_presentation_mask == (active != 0));
    CHECK((((uint64_t)dts.available_ids[1] << 32) | dts.available_ids[0]) == available);
    CHECK((((uint64_t)dts.active_ids[1] << 32) | dts.active_ids[0]) == active);

    ooa_frame_info f = {.struct_size = sizeof(f)};
    CHECK(api.frame_info(frame, &f) == OOA_OK && f.intent == OOA_COMPLETE_SCENE && f.scene_bound);
    CHECK(f.epoch == stream_epoch && f.access_unit == au && f.start_sample == start + au * tick);
    CHECK(f.source_known && f.source_byte_offset == origin + offset && f.sample_count == tick && f.signal_count == 2);
    CHECK(f.element_count == (selection ? selection - (au == 0) : 2u) && f.update_count == f.element_count);
    waveforms(frame, au * tick, tick);
    uint64_t seen = 0;
    for (unsigned i = 0; i < f.element_count; ++i) {
        ooa_element_view e = {.struct_size = sizeof(e)};
        ooa_update_view u = {.struct_size = sizeof(u)};
        CHECK(api.frame_element(frame, i, &e) == OOA_OK && e.kind == OOA_OBJECT);
        CHECK(api.frame_update(frame, i, &u) == OOA_OK && u.element_id == e.element_id);
        const uint64_t id = e.element_id >> 8;
        CHECK(id < 64 && e.element_id == 1 + 256 * id);
        seen |= UINT64_C(1) << id;
        const unsigned channel = id == 7 || id == 41;
        CHECK(e.signal_count == 1 && e.signal_ids && e.signal_ids[0] == first_signal + channel);
        if (selection) {
            CHECK(u.first.position.x == 0 && u.first.position.y == 1 && u.first.position.z == 0);
            CHECK(u.first.gain == 1);
        } else {
            endpoint(u.first, channel, surrounds, au == 1 || au == 2 ? tick : 0);
        }
    }
    CHECK(seen == active);
}

static void metadata_parts(const char* dir, uint8_t* data) {
    for (int split = 0; split <= 1; ++split) {
        const uint32_t size = load(dir, split ? "parts.dtsuhd" : "parts-reference.dtsuhd", data);
        uint32_t lengths[4] = {0};
        for (unsigned count = 0; count <= 2; ++count) {
            const ooa_dts_config cfg = {.struct_size = sizeof(cfg), .epoch = epoch, .start_sample = start,
                .source_byte_offset = origin, .presentation = OOA_DTS_UHD_OBJECTS,
                .input_mode = count == 1 ? OOA_ACCESS_UNIT : OOA_BYTE_STREAM,
                .required_flags = count ? OOA_DTS_SELECT_OBJECTS : 0, .object_count = count, .object_ids = {41, 16}};
            ooa_dts_reader* reader = NULL;
            CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
            uint32_t used, offset = 0;
            ooa_frame* frame = NULL;
            for (unsigned au = 0; au < 4; ++au) {
                const uint32_t begin = offset;
                if (au == 1) {
                    /* Clone before ID 41 first appears, including a partial
                       predictive header in the sliced input. */
                    if (count == 2) {
                        CHECK(api.dts_push(reader, data + offset, 5, &used, &frame) == OOA_NEED_INPUT);
                        CHECK(used == 5 && !frame);
                        offset += used;
                    }
                    ooa_dts_reader* copy = NULL;
                    CHECK(api.dts_clone(reader, epoch + 1, &copy) == OOA_OK && copy);
                    api.dts_destroy(reader);
                    reader = copy;
                }
                ooa_status status;
                do {
                    uint32_t n = count == 1 ? lengths[au] : size - offset;
                    if (count == 2 && n > 113) n = 113;
                    status = api.dts_push(reader, data + offset, n, &used, &frame);
                    CHECK(used && used <= n);
                    offset += used;
                    if (status == OOA_NEED_INPUT) CHECK(!frame && used == n && count == 2 && offset < size);
                } while (status == OOA_NEED_INPUT);
                CHECK(status == OOA_OK && frame);
                if (!count) lengths[au] = offset - begin;
                CHECK(offset - begin == lengths[au]);
                parts_frame(frame, au, epoch + (au != 0), count, begin, lengths[au]);
                api.frame_release(frame);
            }
            CHECK(offset == size && api.dts_finish(reader, &frame) == OOA_END && !frame);
            CHECK(api.dts_reset(reader, epoch + 2, start, origin) == OOA_OK);
            CHECK(api.dts_push(reader, data, lengths[0], &used, &frame) == OOA_OK && used == lengths[0] && frame);
            api.dts_destroy(reader);
            parts_frame(frame, 0, epoch + 2, count, 0, lengths[0]);
            api.frame_release(frame);
        }
    }
}

static void presentations(const char* dir, uint8_t* data) {
    const uint32_t select = OOA_DTS_SELECT_UHD_PRESENTATION;
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_DTS_UHD_OBJECTS,
                                  .required_flags = select};
    ooa_capability_info cap = {.struct_size = sizeof(cap)};
    ooa_dts_config cfg = {.struct_size = sizeof(cfg), .required_flags = select, .input_mode = OOA_BYTE_STREAM,
                          .presentation = OOA_DTS_UHD_OBJECTS, .epoch = epoch, .start_sample = start,
                          .source_byte_offset = origin};
    ooa_dts_reader* reader = NULL;
    if (api.abi_minor < 28) {
        CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
        CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
        return;
    }
    query.required_flags |= OOA_SCENE_CLONEABLE | OOA_DTS_UHD_INDEX_LAST | OOA_DTS_UHD_SCALE_TABLE_25;
    CHECK(api.query_capability(&query, &cap) == OOA_OK && cap.supported);
    query.required_flags = cfg.required_flags = select | OOA_DTS_SELECT_OBJECTS;
    CHECK(api.query_capability(&query, &cap) == OOA_UNSUPPORTED);
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    cfg.required_flags = select;
    cfg.presentation = OOA_DTS_NATIVE_XLL_V1;
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    cfg.presentation = OOA_DTS_UHD_OBJECTS;
    cfg.struct_size = offsetof(ooa_dts_config, uhd_presentation);
    CHECK(api.dts_create(&cfg, &reader) == OOA_ABI_MISMATCH && !reader);
    cfg.struct_size = sizeof(cfg);
    cfg.uhd_presentation = 32;
    CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
    cfg.uhd_presentation = 2; /* A third selectable AP is absent. */
    CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
    uint32_t size = load(dir, "presentations.dtsuhd", data);
    uint32_t used;
    ooa_frame* frame = NULL;
    CHECK(api.dts_push(reader, data, size, &used, &frame) == OOA_UNSUPPORTED && !frame);
    api.dts_destroy(reader);

    /* Default ignores the ordinal. Then select each ordinal and IDs across APs. */
    const struct { uint32_t flags, ordinal, ap; } modes[] = {
        {0, 31, 1}, {select, 0, 1}, {select, 1, 2}, {OOA_DTS_SELECT_OBJECTS, 0, UINT32_MAX}
    };
    for (int scaled = 0; scaled <= 1; ++scaled) {
        if (scaled) size = load(dir, "presentation-scales.dtsuhd", data);
        for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
            cfg.required_flags = modes[i].flags | (scaled ? OOA_DTS_UHD_SCALE_TABLE_25 : 0);
            cfg.uhd_presentation = modes[i].ordinal;
            cfg.object_count = modes[i].flags == OOA_DTS_SELECT_OBJECTS ? 2 : 0;
            cfg.object_ids[0] = scaled ? 15 : 7;
            cfg.object_ids[1] = 21;
            CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
            uint32_t offset = 0;
            for (unsigned au = 0; au < 4; ++au) {
                /* AU 2 inherits the updated AP0 mask but reverses its packed IDs. */
                if (au == 2) {
                    ooa_dts_reader* copy = NULL;
                    CHECK(api.dts_clone(reader, epoch + 1, &copy) == OOA_OK && copy);
                    api.dts_destroy(reader);
                    reader = copy;
                }
                CHECK(api.dts_push(reader, data + offset, size - offset, &used, &frame) == OOA_OK && frame);
                CHECK(used && used <= size - offset);
                offset += used;
                presentation_frame(frame, au, epoch + (au >= 2), modes[i].ap, scaled);
                api.frame_release(frame);
            }
            CHECK(offset == size && api.dts_finish(reader, &frame) == OOA_END && !frame);
            CHECK(api.dts_reset(reader, epoch + 2, start, origin) == OOA_OK);
            CHECK(api.dts_push(reader, data, size, &used, &frame) == OOA_OK && frame);
            api.dts_destroy(reader);
            presentation_frame(frame, 0, epoch + 2, modes[i].ap, scaled);
            api.frame_release(frame);
        }
    }
}
#endif

#if OOA_ABI_MINOR >= 36
static void adjustment_config(void) {
    struct extended { ooa_dts_uhd_adjustment value; uint64_t extra; } entries[224] = {0};
    for (unsigned i = 0; i < 224; ++i) {
        entries[i].value.struct_size = sizeof(entries[i]);
        entries[i].value.object_id = i;
    }
    ooa_dts_config cfg = {.struct_size = sizeof(cfg), .presentation = OOA_DTS_UHD_OBJECTS,
        .required_flags = OOA_DTS_UHD_ADJUSTMENTS, .uhd_adjustments = {entries, 224, sizeof(entries[0])}};
    ooa_dts_reader* reader = NULL;
    if (api.abi_minor < 36) {
        CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
        return;
    }
    CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
    api.dts_destroy(reader);
    cfg.presentation = OOA_DTS_NATIVE_XLL_V1;
    CHECK(api.dts_create(&cfg, &reader) == OOA_UNSUPPORTED && !reader);
    cfg.presentation = OOA_DTS_UHD_OBJECTS;
    cfg.struct_size = offsetof(ooa_dts_config, uhd_adjustments) + sizeof(cfg.uhd_adjustments) - 1;
    CHECK(api.dts_create(&cfg, &reader) == OOA_ABI_MISMATCH && !reader);
    cfg.required_flags = 0;
    CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader); /* Ignore a partial array descriptor. */
    api.dts_destroy(reader);
    cfg.struct_size = sizeof(cfg);
    CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
    cfg.required_flags = OOA_DTS_UHD_ADJUSTMENTS;
    cfg.uhd_adjustments.count = 0;
    CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
    cfg.uhd_adjustments.count = 225;
    CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
    cfg.uhd_adjustments.count = 2;
    cfg.uhd_adjustments.stride = sizeof(entries[0]) - 1;
    CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
    cfg.uhd_adjustments.stride = sizeof(entries[0]);
    entries[1].value.struct_size = offsetof(ooa_dts_uhd_adjustment, elevation_delta);
    CHECK(api.dts_create(&cfg, &reader) == OOA_ABI_MISMATCH && !reader);
    const ooa_dts_uhd_adjustment invalid[] = {
        {.object_id = 0}, /* duplicate */
        {.object_id = 224}, /* group */
        {.object_id = 1, .gain_db = NAN},
        {.object_id = 1, .gain_db = 12.1},
        {.object_id = 1, .azimuth_delta = -181},
        {.object_id = 1, .elevation_delta = INFINITY}
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        entries[1].value = invalid[i];
        entries[1].value.struct_size = sizeof(entries[1].value);
        CHECK(api.dts_create(&cfg, &reader) == OOA_INVALID_ARGUMENT && !reader);
    }
}

static void dialogue_pcm(const ooa_frame* frame, unsigned au, uint64_t stream_epoch, unsigned adjusted);

static void dialogue_frame(const ooa_frame* frame, unsigned au, uint64_t stream_epoch, uint32_t flags) {
    const unsigned adjusted = (flags & OOA_DTS_UHD_ADJUSTMENTS) != 0;
    ooa_dts_info info = {.struct_size = sizeof(info)};
    CHECK(api.dts_frame_info(frame, &info) == OOA_OK && info.uhd_objects.count == 1);
    CHECK(info.written_size >= offsetof(ooa_dts_info, uhd_objects) + sizeof(info.uhd_objects));
    const ooa_dts_uhd_object* o = object_at(info.uhd_objects, 0);
    CHECK(o->object_id == 7 && o->presentation_index == 0 && o->object_type == 6 && o->importance == 5);
    CHECK(o->loudness_present && o->loudness_code == (adjusted ? 0u : 63u));
    CHECK(o->integrated_loudness == (adjusted ? -61 : 0));
    CHECK(o->match_replaced == adjusted && o->match_similar == !adjusted);
    CHECK(o->interactive == adjusted && o->limits_present == adjusted);
    if (adjusted) {
        CHECK(o->max_boost_db == 12 && o->max_attenuation_db == 200);
        CHECK(o->max_azimuth_delta == 45 && o->max_elevation_delta == 30);
    }
#if OOA_ABI_MINOR >= 37
    if (api.abi_minor >= 37) CHECK(!info.uhd_static_metadata.count);
#endif
    dialogue_pcm(frame, au, stream_epoch, adjusted);
}

/* One centred dialogue signal. Offsetting by +30 degrees moves it to
   the left speaker. Neither metadata nor adjustments change the XLL plane. */
static void dialogue_pcm(const ooa_frame* frame, unsigned au, uint64_t stream_epoch, unsigned adjusted) {
    const double scale = adjusted ? 0.5 : 1.0;
    for (unsigned step = 0; step < 2; ++step) {
        ooa_update_view u = {.struct_size = sizeof(u)};
        CHECK(api.frame_update(frame, step, &u) == OOA_OK && u.element_id == 1 + 256 * 7);
        CHECK(fabs(u.first.position.x - (adjusted ? -0.5 : 0)) < 1e-12);
        CHECK(fabs(u.first.gain - scale) < 1e-12 && fabs(u.last.gain - scale) < 1e-12);
    }
    if (!supported(OOA_CAP_SCENE_RENDER)) return;
    const ooa_render_config cfg = {.struct_size = sizeof(cfg), .profile = OOA_SCENE_PROFILE,
                                   .sample_rate = 48000, .layout = OOA_5_1, .epoch = stream_epoch};
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK && renderer);
    float audio[6][2 * tick];
    float* planes[6];
    for (unsigned c = 0; c < 6; ++c) planes[c] = audio[c];
    const ooa_audio_buffer buffer = {sizeof(buffer), 6, 2 * tick, planes, NULL};
    ooa_render_result out = {.struct_size = sizeof(out)};
    CHECK(api.renderer_process(renderer, frame, &buffer, &out) == OOA_OK && out.output_frames == 2 * tick);
#if OOA_ABI_MINOR >= 38
    if (api.abi_minor >= 38) CHECK(!out.dts_playback.active);
#endif
    ooa_signal_view signal = {.struct_size = sizeof(signal)};
    CHECK(api.frame_signal(frame, 0, &signal) == OOA_OK && signal.sample_count == 2 * tick && signal.sample_stride == 1);
    for (unsigned i = 0; i < 2 * tick; ++i) {
        const unsigned t = au * 2 * tick + i;
        const double pcm_value = (1000 + t) / ((t & 1) ? -32768.0 : 32768.0);
        CHECK(signal.samples[i] == pcm_value);
        for (unsigned c = 0; c < 6; ++c)
            CHECK(fabs(audio[c][i] - (c == (adjusted ? 0u : 2u) ? scale * pcm_value : 0)) < 1e-6);
    }
    api.renderer_destroy(renderer);
}

static void dialogue(const char* dir, uint8_t* data, int adjusted) {
    const uint32_t size = load(dir, adjusted ? "interaction.dtsuhd" : "loudness.dtsuhd", data);
    ooa_dts_uhd_adjustment a = {.struct_size = sizeof(a), .object_id = 7,
                                .gain_db = -6.020599913279624, .azimuth_delta = adjusted ? 46 : 30};
    ooa_dts_config cfg = {.struct_size = sizeof(cfg), .presentation = OOA_DTS_UHD_OBJECTS,
        .required_flags = OOA_DTS_UHD_ADJUSTMENTS | OOA_DTS_SELECT_UHD_PRESENTATION,
        .input_mode = OOA_BYTE_STREAM, .epoch = epoch, .uhd_adjustments = {&a, 1, sizeof(a)}};
    /* A noninteractive object or a stream-specific limit is known only at decode time. */
    ooa_dts_reader* reader = NULL;
    CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
    uint32_t used;
    ooa_frame* frame = NULL;
    CHECK(api.dts_push(reader, data, size, &used, &frame) == OOA_INVALID_ARGUMENT && !frame);
    ooa_diagnostic diag = {.struct_size = sizeof(diag)};
    CHECK(api.dts_diagnostic(reader, &diag) == OOA_OK && diag.status == OOA_INVALID_ARGUMENT);
    CHECK(diag.au_known && !diag.access_unit && diag.byte_known && !diag.source_byte_offset);
    api.dts_destroy(reader);
    if (adjusted) {
        a.azimuth_delta = 30;
    } else {
        cfg.required_flags = 0;
        cfg.struct_size = offsetof(ooa_dts_config, uhd_adjustments); /* ABI 1.35 */
    }
    CHECK(api.dts_create(&cfg, &reader) == OOA_OK && reader);
    a.azimuth_delta = -30;
    a.gain_db = -200; /* The reader owns its copy. */
    verify_stream(reader, data, size, cfg.required_flags, 3, dialogue_frame);
}
#endif

#if OOA_ABI_MINOR >= 37
static void static_frame(const ooa_frame* frame, unsigned au, uint64_t stream_epoch, uint32_t flags) {
    (void)flags;
    ooa_dts_info info = {.struct_size = offsetof(ooa_dts_info, uhd_static_metadata)};
    CHECK(api.dts_frame_info(frame, &info) == OOA_OK && info.written_size == info.struct_size);
    CHECK(info.uhd_objects.count == 1 && object_at(info.uhd_objects, 0)->object_id == 7);
    info.struct_size = sizeof(info);
    CHECK(api.dts_frame_info(frame, &info) == OOA_OK);
    CHECK(info.written_size >= offsetof(ooa_dts_info, uhd_static_metadata) + sizeof(info.uhd_static_metadata));
    const ooa_array rows = info.uhd_static_metadata;
    const ooa_dts_uhd_static_metadata* md = rows.data;
    CHECK(rows.count == 1 && md && md->struct_size >= sizeof(*md) && md->struct_size <= rows.stride);
    const int extended = au >= 4, reused = au == 2 || au == 3, complete = au != 0 && au != 4;
    CHECK(md->presentation_index == 0 && md->packet_count == 2 && md->packet_bytes == (extended ? 7u : 3u));
    CHECK(md->packets_received == (au == 6 ? 2u : 1u + au % 2));
    CHECK(md->nominal == !extended && md->update == !reused && md->reused == (unsigned)reused);
    CHECK(md->complete == (unsigned)complete && md->measurement_count == (extended ? 2u : 3u));
    CHECK(md->available_measurements == (complete ? md->measurement_count : 1u));
    CHECK(md->offline_present == (extended && complete));
    if (md->offline_present) CHECK(md->offline);
    const ooa_dts_uhd_measurement expected[][3] = {
        {{28, 1, 3, -24}, {11, 2, 2, -29.5}, {41, 3, 1, -20.5}},
        {{32, 1, 4, -23}, {0, 10, 5, -40}}
    };
    for (unsigned i = 0; i < md->available_measurements; ++i) {
        const ooa_dts_uhd_measurement* m = &md->measurements[i];
        const ooa_dts_uhd_measurement* ref = &expected[extended][i];
        CHECK(m->loudness_code == ref->loudness_code && m->integrated_loudness == ref->integrated_loudness);
        CHECK(m->asset_type == ref->asset_type && m->measurement_type == ref->measurement_type);
    }
    const ooa_dts_uhd_drc_profile* p = md->profiles;
    CHECK(p[0].curve_present == (extended && complete) && p[0].smoothing_present == (extended && complete));
    CHECK(p[1].curve_present == (unsigned)complete && !p[1].smoothing_present);
    if (complete) CHECK(p[1].curve_index == (extended ? 0u : 5u));
    CHECK(!p[2].curve_present && !p[2].smoothing_present);
    if (extended && complete) {
        const double curve[] = {10, 4, 8, 5, -5, 8, -25};
        const unsigned codes[] = {5, 44, 20, 63, 33, 53};
        const double smoothing[] = {1, 100, 100, 2000, 10, 0.01};
        CHECK(p[0].curve_index == 15 && p[0].curve_code == 11482);
        for (unsigned i = 0; i < 7; ++i) CHECK(p[0].curve_parameters[i] == curve[i]);
        for (unsigned i = 0; i < 6; ++i) {
            CHECK(p[0].smoothing_codes[i] == codes[i]);
            CHECK(fabs(p[0].smoothing_parameters[i] - smoothing[i]) < 1e-12);
        }
    }
    dialogue_pcm(frame, au, stream_epoch, 0);
}
#endif

#if OOA_ABI_MINOR >= 38
static ooa_render_config level_config(void) {
    const ooa_render_config cfg = {.struct_size = sizeof(cfg), .profile = OOA_SCENE_PROFILE,
        .epoch = epoch, .sample_rate = 48000, .layout = OOA_5_1, .required_flags = OOA_RENDER_DTS_UHD_V1,
        .dts_playback = {.target_known = 1, .target_loudness = -27}};
    return cfg;
}

static void level_contract(void) {
    ooa_render_config cfg = level_config();
    ooa_renderer* renderer = NULL;
    if (api.abi_minor < 38) {
        CHECK(api.renderer_create(&cfg, &renderer) == OOA_UNSUPPORTED && !renderer);
        return;
    }
    cfg.profile = OOA_OAMD_PROFILE;
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_UNSUPPORTED && !renderer);
    cfg.profile = OOA_SCENE_PROFILE;
    cfg.struct_size = offsetof(ooa_render_config, dts_playback) + sizeof(cfg.dts_playback) - 1;
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_ABI_MISMATCH && !renderer);
    cfg.required_flags = 0;
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK && renderer);
    api.renderer_destroy(renderer);
    cfg.struct_size = sizeof(cfg);
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
    cfg.required_flags = OOA_RENDER_DTS_UHD_V1;
    const ooa_dts_playback invalid[] = {{0, 0, 0}, {2, 0, -24}, {0, 4, 0}, {0, OOA_DTS_DRC_LOW, -24},
                                        {1, 0, -41}, {1, 0, 0.1}, {1, 0, NAN}, {1, 0, INFINITY}};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        cfg.dts_playback = invalid[i];
        CHECK(api.renderer_create(&cfg, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
    }
    cfg.dts_playback.target_known = 1;
    for (int db = -40; db <= 0; db += 40) {
        cfg.dts_playback.target_loudness = db;
        CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK && renderer);
        api.renderer_destroy(renderer);
    }
}

enum { block = 2 * tick };
static ooa_status levels(ooa_renderer* renderer, const ooa_frame* frame, float pcm[6][block],
                         unsigned capacity_frames, ooa_render_result* result) {
    float* channels[6];
    for (unsigned i = 0; i < 6; ++i) channels[i] = pcm[i];
    const ooa_audio_buffer output = {sizeof(output), 6, capacity_frames, channels, NULL};
    return api.renderer_process(renderer, frame, &output, result);
}

/* The default high curve is unavailable. A first-packet measurement
   still normalizes the signal while the remaining parameters assemble. */
static void distributed_levels(const char* dir, uint8_t* data) {
    const uint32_t size = load(dir, "static.dtsuhd", data);
    ooa_render_config cfg = level_config();
    cfg.dts_playback.drc = OOA_DTS_DRC_HIGH;
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK);
    ooa_dts_reader* reader = create(OOA_BYTE_STREAM);
    uint32_t offset = 0;
    for (unsigned au = 0; au < 7; ++au) {
        ooa_frame* frame = NULL;
        uint32_t used;
        CHECK(api.dts_push(reader, data + offset, size - offset, &used, &frame) == OOA_OK && frame);
        offset += used;
        ooa_render_result out = {.struct_size = sizeof(out)};
        float pcm[6][block];
        CHECK(levels(renderer, frame, pcm, block, &out) == OOA_OK && out.output_frames == block);
        const ooa_dts_playback_info* p = &out.dts_playback;
        CHECK(p->active && p->loudness_known && p->drc == OOA_DTS_DRC_HIGH);
        CHECK(p->drc_status == (au == 0 || au == 4 ? OOA_DTS_DRC_PENDING : OOA_DTS_DRC_DEFAULT));
        const double db = au < 4 ? -3 : -4;
        CHECK(p->normalization_db == db && !p->drc_min_db && !p->drc_max_db);
        const double scale = pow(10, db / 20);
        for (unsigned i = 0; i < block; ++i) {
            const unsigned t = block * au + i;
            const double sample = (1000 + t) / ((t & 1) ? -32768.0 : 32768.0);
            CHECK(fabs(pcm[2][i] - sample * scale) < 1e-7);
        }
        api.frame_release(frame);
    }
    api.renderer_destroy(renderer);
    api.dts_destroy(reader);
}

/* Curve 11482: the ramp starts above the upward knee and crosses
   the null region. The second measurement puts it past the downward knee. */
static double instant_gain(double db) {
    if (db < -5) return (-5 - db) * 7 / 8;
    if (db <= 10) return 0;
    if (db <= 15) return (10 - db) * 3 / 4;
    return 11.25 + (db - 15) / 8 - db;
}

static void compression(const char* dir, uint8_t* data, int smooth) {
    const uint32_t size = load(dir, smooth ? "playback.dtsuhd" : "playback-instant.dtsuhd", data);
    ooa_render_config cfg = level_config();
    if (smooth) cfg.dts_playback = (ooa_dts_playback){0};
    cfg.dts_playback.drc = OOA_DTS_DRC_LOW;
    ooa_renderer* renderer = NULL;
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK);
    ooa_dts_reader* reader = create(OOA_BYTE_STREAM);
    uint32_t offset = 0;
    ooa_frame* first = NULL;
    float pcm[6][block], previous[6][block];
    ooa_render_result out = {.struct_size = sizeof(out)};
    /* The ramp is monotone and never exceeds ten times the tracked
       power. Only the 100 ms slow attack applies, even across AU 4. */
    const double hold = smooth ? exp(-1.0 / 4800) : 0;
    double power = 0;
    for (unsigned au = 0; au < 8; ++au) {
        ooa_frame* frame = NULL;
        uint32_t used;
        CHECK(api.dts_push(reader, data + offset, size - offset, &used, &frame) == OOA_OK && frame);
        offset += used;
        if (au == 6) {
            /* The original has history. A short destination followed by
               retry must agree with the clone on every channel. */
            ooa_renderer* copy = NULL;
            CHECK(api.renderer_clone(renderer, epoch, &copy) == OOA_OK && copy);
            CHECK(levels(renderer, frame, pcm, block - 1, &out) == OOA_BUFFER_TOO_SMALL);
            CHECK(out.required_frames == block && !out.committed_frames && !out.dts_playback.active);
            float expected[6][block];
            CHECK(levels(copy, frame, expected, block, &out) == OOA_OK);
            api.renderer_destroy(copy);
            CHECK(levels(renderer, frame, pcm, block, &out) == OOA_OK && !memcmp(pcm, expected, sizeof(pcm)));
        } else CHECK(levels(renderer, frame, pcm, block, &out) == OOA_OK);
        const double measured = au < 4 ? -24 : -32;
        const double norm = smooth ? 0 : -27 - measured;
        const ooa_dts_playback_info* p = &out.dts_playback;
        CHECK(out.written_size >= offsetof(ooa_render_result, dts_playback) + sizeof(*p));
        CHECK(p->active && !p->presentation_index && p->loudness_known && p->measured_loudness == measured);
        CHECK(p->normalization_db == norm && p->drc == OOA_DTS_DRC_LOW && p->drc_status == OOA_DTS_DRC_APPLIED);
        CHECK(p->curve_index == 15 && p->custom_smoothing == (unsigned)smooth);
        double low = INFINITY, high = -INFINITY;
        for (unsigned i = 0; i < block; ++i) {
            const double raw = (1000 + au * block + i) / ((i & 1) ? -32768.0 : 32768.0);
            const double db = 20 * log10(pcm[2][i] / raw) - norm;
            power = !au && !i ? raw * raw : hold * power + (1 - hold) * raw * raw;
            CHECK(fabs(db - instant_gain(10 * log10(power) - measured)) < 1e-5);
            if (db < low) low = db;
            if (db > high) high = db;
        }
        CHECK(fabs(p->drc_min_db - low) < 1e-5 && fabs(p->drc_max_db - high) < 1e-5);
        if (!au) {
            first = frame;
            memcpy(previous, pcm, sizeof(pcm));
        } else api.frame_release(frame);
    }
    CHECK(api.renderer_drain(renderer, &out) == OOA_END && !out.dts_playback.active);
    CHECK(api.renderer_reset(renderer, epoch) == OOA_OK);
    out.struct_size = offsetof(ooa_render_result, dts_playback) + sizeof(out.dts_playback) - 1;
    out.dts_playback.active = UINT32_MAX;
    CHECK(levels(renderer, first, pcm, block, &out) == OOA_OK && !memcmp(previous, pcm, sizeof(pcm)));
    CHECK(out.written_size == offsetof(ooa_render_result, dts_playback) && out.dts_playback.active == UINT32_MAX);
    api.frame_release(first);
    api.renderer_destroy(renderer);
    api.dts_destroy(reader);
}

static void programme_selection(const char* dir, uint8_t* data) {
    const uint32_t size = load(dir, "playback-aps.dtsuhd", data);
    const ooa_dts_uhd_adjustment a = {.struct_size = sizeof(a), .object_id = 7, .gain_db = -6.020599913279624};
    for (int subset = 0; subset < 2; ++subset) {
        ooa_dts_config input = {.struct_size = sizeof(input), .input_mode = OOA_BYTE_STREAM,
            .presentation = OOA_DTS_UHD_OBJECTS, .epoch = epoch, .required_flags = OOA_DTS_UHD_ADJUSTMENTS,
            .uhd_adjustments = {&a, 1, sizeof(a)}};
        if (subset) {
            input.required_flags |= OOA_DTS_SELECT_OBJECTS;
            input.object_count = 1;
            input.object_ids[0] = 7;
        } else {
            input.required_flags |= OOA_DTS_SELECT_UHD_PRESENTATION;
            input.uhd_presentation = 1;
        }
        ooa_dts_reader* reader = NULL;
        CHECK(api.dts_create(&input, &reader) == OOA_OK);
        ooa_frame* frame = NULL;
        uint32_t used;
        CHECK(api.dts_push(reader, data, size, &used, &frame) == OOA_OK && frame);
        api.dts_destroy(reader);
        ooa_render_config cfg = level_config();
        ooa_renderer* renderer = NULL;
        CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK);
        float pcm[6][block];
        ooa_render_result out = {.struct_size = sizeof(out)};
        const ooa_status status = levels(renderer, frame, pcm, block, &out);
        if (subset) {
            CHECK(status == OOA_UNSUPPORTED && !out.dts_playback.active);
            ooa_diagnostic d = {.struct_size = sizeof(d)};
            CHECK(api.renderer_diagnostic(renderer, &d) == OOA_OK && d.stage == OOA_STAGE_SCENE_RENDER);
        } else {
            const ooa_dts_playback_info* p = &out.dts_playback;
            CHECK(status == OOA_OK && p->active && p->presentation_index == 1);
            CHECK(p->measured_loudness == -18 && p->normalization_db == -9 && p->drc_status == OOA_DTS_DRC_DISABLED);
            const double multiplier = pow(10, -9.0 / 20);
            for (unsigned i = 0; i < block; ++i) {
                const double sample = (1000 + i) / ((i & 1) ? -32768.0 : 32768.0);
                CHECK(fabs(pcm[0][i] - sample * multiplier) < 1e-7);
                CHECK(fabs(pcm[2][i] - 0.5 * sample * multiplier) < 1e-7);
            }
        }
        api.renderer_destroy(renderer);
        api.frame_release(frame);
    }
}
#endif

#if OOA_ABI_MINOR >= 99
static void sync_incomplete(const ooa_dts_uhd_sync* result, uint32_t offset, uint32_t required) {
    CHECK(result->offset == offset && result->required_bytes == required);
    CHECK(!result->frame_bytes && !result->ftoc_bytes && !result->full_channel);
    CHECK(!result->sample_rate && !result->sample_count);
#if OOA_ABI_MINOR >= 122
    if (api.abi_minor >= 122)
        CHECK(!result->uhd_clock.rate_hz && !result->uhd_clock.time_code_present && !result->uhd_clock.sync_frame);
#endif
}

static void sync_search(const char* dir, uint8_t* data) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_DTS_UHD_SYNC};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    const size_t slot = offsetof(ooa_api_v1, dts_uhd_find_sync);
    if (api.abi_minor < 99) {
        CHECK(api.written_size <= slot && !api.dts_uhd_find_sync);
        CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
        return;
    }
    CHECK(api.written_size >= slot + sizeof(api.dts_uhd_find_sync) && api.dts_uhd_find_sync);
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported);
    query.required_flags = OOA_SCENE_CLONEABLE;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
    ooa_dts_uhd_sync result = {.struct_size = sizeof(result)};
    CHECK(api.dts_uhd_find_sync(NULL, 0, 0, NULL) == OOA_INVALID_ARGUMENT);
    CHECK(api.dts_uhd_find_sync(NULL, 1, 0, &result) == OOA_INVALID_ARGUMENT);
    CHECK(api.dts_uhd_find_sync(NULL, 0, 2, &result) == OOA_INVALID_ARGUMENT);
    CHECK(api.dts_uhd_find_sync(NULL, 0, 0, &result) == OOA_NEED_INPUT);
    sync_incomplete(&result, 0, 4);
    CHECK(api.dts_uhd_find_sync(NULL, 0, 1, &result) == OOA_END);
    sync_incomplete(&result, 0, 0);

    // A bad directory precedes the sync AU and its predictive update.
    // The first read ends three bytes into the valid sync word.
    enum { ftoc = 18, lead = ftoc + 1 };
    const uint32_t size = load(dir, "movement.dtsuhd", data);
    const uint32_t split = size / 2 + 8;
    CHECK(split > lead && size <= capacity - lead);
    memmove(data + lead, data, size);
    data[ftoc - 1] ^= 1;
    data[ftoc] = 0;
    result.struct_size = offsetof(ooa_dts_uhd_sync, frame_bytes) - 1;
    CHECK(api.dts_uhd_find_sync(data, lead + 3, 0, &result) == OOA_ABI_MISMATCH);
    ++result.struct_size;
    result.frame_bytes = UINT32_MAX;
    CHECK(api.dts_uhd_find_sync(data, lead + 3, 0, &result) == OOA_NEED_INPUT);
    size_t capacity_needed = sizeof(result);
#if OOA_ABI_MINOR >= 122
    if (api.abi_minor < 122) capacity_needed = offsetof(ooa_dts_uhd_sync, uhd_clock);
#endif
    CHECK(result.written_size == result.struct_size && result.required_size >= capacity_needed);
    CHECK(result.offset == lead && result.required_bytes == 4 && result.frame_bytes == UINT32_MAX);

    // Retain exactly the suffix and extend it to each requested size.
    const uint8_t* unit = data + result.offset;
    result.struct_size = sizeof(result);
    while (result.required_bytes < split) {
        const uint32_t available = result.required_bytes;
        CHECK(api.dts_uhd_find_sync(unit, available, 0, &result) == OOA_NEED_INPUT);
        CHECK(!result.offset && result.required_bytes > available && result.required_bytes <= split);
    }
    CHECK(api.dts_uhd_find_sync(unit, split, 0, &result) == OOA_OK);
    CHECK(result.written_size == capacity_needed && !result.offset && !result.required_bytes);
    CHECK(result.frame_bytes == split && result.ftoc_bytes == ftoc && !result.full_channel);
    CHECK(result.sample_rate == 48000 && result.sample_count == tick);
#if OOA_ABI_MINOR >= 122
    if (api.abi_minor >= 122) {
        CHECK(result.uhd_clock.rate_hz == 48000 && result.uhd_clock.duration_ticks == tick);
        CHECK(result.uhd_clock.sync_frame && !result.uhd_clock.time_code_present);
        // A short caller gets the complete 1.121 prefix and no partial clock.
        for (size_t size = offsetof(ooa_dts_uhd_sync, uhd_clock); size < sizeof(result); ++size) {
            ooa_dts_uhd_sync short_out;
            memset(&short_out, 0xcc, sizeof(short_out));
            short_out.struct_size = (uint32_t)size;
            CHECK(api.dts_uhd_find_sync(unit, split, 0, &short_out) == OOA_OK);
            CHECK(short_out.written_size == offsetof(ooa_dts_uhd_sync, uhd_clock));
            CHECK(short_out.sample_count == tick && short_out.frame_bytes == split);
            for (size_t j = short_out.written_size; j < sizeof(short_out); ++j)
                CHECK(((const unsigned char*)&short_out)[j] == 0xcc);
        }
    }
#endif
    CHECK(api.dts_uhd_find_sync(data, lead + split - 1, 0, &result) == OOA_NEED_INPUT);
    sync_incomplete(&result, lead, split);
    CHECK(api.dts_uhd_find_sync(data, lead + split - 1, 1, &result) == OOA_END);
    sync_incomplete(&result, lead + split - 1, 0);
    CHECK(api.dts_uhd_find_sync(unit + split, size - split, 1, &result) == OOA_END);
    sync_incomplete(&result, size - split, 0);

    CHECK(api.dts_uhd_find_sync(data, lead + size, 1, &result) == OOA_OK);
    CHECK(result.offset == lead && result.frame_bytes == split && !result.required_bytes);
    ooa_dts_reader* reader = create(OOA_ACCESS_UNIT);
    uint32_t used;
    ooa_frame* frame = NULL;
    CHECK(api.dts_push(reader, unit + split, size - split, &used, &frame) == OOA_CORRUPT && !frame);
    CHECK(api.dts_reset(reader, epoch + 1, start, origin + result.offset) == OOA_OK);
    for (unsigned i = 0; i < 2; ++i) {
        const uint32_t pos = result.offset + (i ? result.frame_bytes : 0);
        const uint32_t length = i ? size - result.frame_bytes : result.frame_bytes;
        CHECK(api.dts_push(reader, data + pos, length, &used, &frame) == OOA_OK && frame && used == length);
        verify(frame, surrounds, i, pos, length, epoch + 1);
        api.frame_release(frame);
    }
    CHECK(api.dts_finish(reader, &frame) == OOA_END && !frame);
    api.dts_destroy(reader);
}
#endif

#if OOA_ABI_MINOR >= 39
static void pbr_frame(const ooa_frame* frame, unsigned au, unsigned first, unsigned rate, uint64_t current_epoch,
                      uint32_t offset, uint32_t bytes) {
    const unsigned high = rate == 192000;
    const unsigned samples = high ? 4 * tick : tick;
    const unsigned delay[] = {0, 2, 0, 1, 1, 0, 0, 0};
    const unsigned muted = au < 3 || au < first + delay[first];
    ooa_frame_info f = {.struct_size = sizeof(f)};
    CHECK(api.frame_info(frame, &f) == OOA_OK && f.profile == OOA_SCENE_PROFILE);
    CHECK(f.epoch == current_epoch && f.sequence == au - first && f.access_unit == au - first);
    CHECK(f.sample_rate == rate && f.start_sample == start + au * samples && f.sample_count == samples);
    CHECK(f.source_known && f.source_byte_offset == origin + offset);
    CHECK(f.base_decoded == !muted && f.scene_bound == !muted);
    CHECK(f.element_count == (muted ? 0u : 2u) && f.update_count == f.element_count && f.signal_count == f.element_count);
    if (!muted) waveforms(frame, au * samples, samples);

    /* An ABI 1.38 caller still sees authored IDs, including during acquisition. */
    ooa_dts_info d = {.struct_size = offsetof(ooa_dts_info, uhd_pbr), .uhd_pbr = {.enabled = UINT32_MAX}};
    CHECK(api.dts_frame_info(frame, &d) == OOA_OK && d.written_size == d.struct_size);
    CHECK(d.uhd_pbr.enabled == UINT32_MAX && d.profile == OOA_DTS_UHD_XLL && !d.hd_au_flags);
    CHECK(d.access_unit_bytes == bytes && d.uhd_presentation_mask == 1 && !d.uhd_presentation_index);
    CHECK(d.uhd_waveform_count == f.signal_count && d.uhd_objects.count == 2);
    CHECK(d.active_ids[0] == ((1u << 7) | (1u << 11)) && d.available_ids[0] == d.active_ids[0]);
    CHECK(object_at(d.uhd_objects, 0)->object_id == (au % 2 ? 11u : 7u));
    d.struct_size = sizeof(d);
    CHECK(api.dts_frame_info(frame, &d) == OOA_OK &&
          d.written_size >= offsetof(ooa_dts_info, uhd_pbr) + sizeof(d.uhd_pbr));
#if OOA_ABI_MINOR >= 122
    if (api.abi_minor >= 122) {
        CHECK(d.written_size >= offsetof(ooa_dts_info, uhd_clock) + sizeof(d.uhd_clock));
        CHECK(d.uhd_clock.rate_hz == 48000 && d.uhd_clock.duration_ticks == tick);
        CHECK(d.uhd_clock.sync_frame == (au % 2 == 0) && !d.uhd_clock.time_code_present);
    }
#endif
    const ooa_dts_uhd_pbr* p = &d.uhd_pbr;
    /* AU 6 carries all but the last four bytes of AU 7's audio. */
    const unsigned payload[][8] = {
        {12, 16, 504, 1580, 3092, 1056, 4156, 4},
        {12, 16, 504, 6512, 8088, 6116, 14976, 4}
    };
    const unsigned buffered[] = {0, 8, 512, 12, 1024, 0, high ? 7648u : 2076u, 0};
    CHECK(p->enabled && p->muted == muted && p->buffer_bytes == (au ? 131072u : 0u));
    CHECK(p->payload_bytes == payload[high][au] && p->buffered_bytes == buffered[au]);
    CHECK(p->sync_present == (delay[au] != 0 || au == 6) && p->initial_delay_frames == delay[au]);
    CHECK(p->sync_offset_bytes == (delay[au] ? payload[high][au] - buffered[au] : 0));
}

static void pbr_finish(ooa_dts_reader* reader, unsigned rate, unsigned next_au, uint32_t offset,
                       ooa_status expected) {
    ooa_frame* frame = NULL;
    CHECK(api.dts_finish(reader, &frame) == expected && !frame);
    if (expected == OOA_TRUNCATED) {
        ooa_diagnostic d = {.struct_size = sizeof(d)};
        CHECK(api.dts_diagnostic(reader, &d) == OOA_OK && d.status == OOA_TRUNCATED);
        CHECK(d.stage == OOA_STAGE_FRAMING && d.au_known && d.access_unit == next_au);
        CHECK(d.byte_known && d.source_byte_offset == origin + offset);
        CHECK(d.sample_known && d.sample == start + next_au * (rate == 48000 ? tick : 4 * tick));
    }
}

static void pbr_preroll(ooa_dts_reader* reader, const uint8_t* data, const uint32_t* offsets, unsigned rate) {
    /* AU 7 only carries the final four XLL bytes. Warm up through AU 6
       without consuming any of the last representable output interval. */
    const unsigned samples = rate == 48000 ? tick : 4 * tick;
    const uint32_t last = offsets[8] - offsets[7];
    CHECK(api.dts_reset(reader, epoch, INT64_MAX - samples, UINT64_MAX - last) == OOA_OK);
    for (unsigned i = 0; i < 7; ++i)
        CHECK(api.dts_preroll(reader, data + offsets[i], offsets[i + 1] - offsets[i]) == OOA_OK);
    ooa_dts_reader* branch = NULL;
    CHECK(api.dts_clone(reader, epoch + 1, &branch) == OOA_OK);
    CHECK(api.dts_reset(reader, epoch, start, origin) == OOA_OK);
    uint32_t used;
    ooa_frame* frame = NULL;
    CHECK(api.dts_push(branch, data + offsets[7], last, &used, &frame) == OOA_OK && used == last && frame);
    ooa_frame_info info = {.struct_size = sizeof(info)};
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.epoch == epoch + 1);
    CHECK(info.access_unit == 0 && info.sequence == 0 && info.start_sample == INT64_MAX - samples);
    CHECK(info.source_byte_offset == UINT64_MAX - last && info.sample_count == samples);
    waveforms(frame, 7 * samples, samples);
    api.frame_release(frame);
    CHECK(api.dts_preroll(branch, data, offsets[1]) == OOA_INVALID_STATE);
    CHECK(api.dts_finish(branch, &frame) == OOA_END && !frame);
    api.dts_destroy(branch);
}

#if OOA_ABI_MINOR >= 99
static void pbr_resume(ooa_dts_reader* reader, const uint8_t* data, const uint32_t* offsets, unsigned rate,
                       unsigned first, uint32_t pos, const ooa_dts_uhd_sync* sync) {
    CHECK(sync->frame_bytes == offsets[first + 1] - offsets[first] && !sync->required_bytes);
    CHECK(!sync->full_channel && sync->sample_rate == rate && sync->sample_count == (rate == 48000 ? tick : 4 * tick));
    // The host supplies the timestamp independently of the byte loss.
    CHECK(api.dts_reset(reader, epoch + 20, start + first * sync->sample_count, origin + pos) == OOA_OK);
    ooa_frame* frame = NULL;
    for (unsigned au = first; au < 8; ++au) {
        uint32_t used;
        CHECK(api.dts_push(reader, data + pos, offsets[8] - offsets[au], &used, &frame) == OOA_OK && frame);
        CHECK(used == offsets[au + 1] - offsets[au]);
        pbr_frame(frame, au, first, rate, epoch + 20, pos, used);
        api.frame_release(frame);
        pos += used;
    }
    CHECK(api.dts_finish(reader, &frame) == OOA_END && !frame);
}

static void pbr_resync(ooa_dts_reader* reader, const uint8_t* data, const uint32_t* offsets, unsigned rate) {
    // Start on predictive AU 5. Sync AU 6 carries a complete XLL frame
    // and all but the final four bytes of AU 7's audio.
    ooa_dts_uhd_sync sync = {.struct_size = sizeof(sync)};
    CHECK(api.dts_uhd_find_sync(data + offsets[5], offsets[8] - offsets[5], 1, &sync) == OOA_OK);
    const uint32_t pos = offsets[5] + sync.offset;
    CHECK(pos == offsets[6]);
    pbr_resume(reader, data, offsets, rate, 6, pos, &sync);
}
#endif

#if OOA_ABI_MINOR >= 100
static void pbr_loss(uint8_t* data, const uint32_t* offsets, unsigned rate) {
    CHECK(api.written_size >= offsetof(ooa_api_v1, dts_uhd_recover_sync) + sizeof(api.dts_uhd_recover_sync));
    CHECK(api.dts_uhd_recover_sync);
    // AU 2's intact directory now counts the start of AU 4 as its own payload.
    const uint32_t splice = offsets[2] + 52, size = splice + offsets[8] - offsets[4];
    memmove(data + splice, data + offsets[4], offsets[8] - offsets[4]);
    ooa_dts_reader* reader = create(OOA_BYTE_STREAM);
    ooa_frame_info last = {.struct_size = sizeof(last)};
    uint32_t pos = 0;
    for (;;) {
        uint32_t used;
        ooa_frame* frame = NULL;
        const ooa_status status = api.dts_push(reader, data + pos, size - pos, &used, &frame);
        CHECK(used && used <= size - pos);
        pos += used;
        if (status == OOA_CORRUPT && !frame) break;
        CHECK(status == OOA_OK && frame && api.frame_info(frame, &last) == OOA_OK);
        api.frame_release(frame);
    }
    ooa_diagnostic d = {.struct_size = sizeof(d)};
    CHECK(api.dts_diagnostic(reader, &d) == OOA_OK && d.stage == OOA_STAGE_FRAMING && d.byte_known);
    CHECK(last.source_known && last.access_unit == 2 && d.au_known && d.access_unit == 3);
    CHECK(d.sample_known && d.sample == last.start_sample + last.sample_count);
    CHECK(last.source_byte_offset < origin + splice && origin + splice < d.source_byte_offset);
    CHECK(d.source_byte_offset <= origin + pos);

    // Retain the last delivered AU. A plain search rediscovers that old
    // sync. The diagnostic marks the expected boundary within this window.
    uint32_t base = (uint32_t)(last.source_byte_offset - origin);
    uint32_t expected = (uint32_t)(d.source_byte_offset - last.source_byte_offset);
    ooa_dts_uhd_sync sync = {.struct_size = sizeof(sync)};
    CHECK(api.dts_uhd_find_sync(data + base, pos - base, 0, &sync) == OOA_OK);
    CHECK(!sync.offset && sync.frame_bytes == expected);
    CHECK(api.dts_uhd_recover_sync(data + base, expected - 1, expected, 0, &sync) == OOA_INVALID_ARGUMENT);
    CHECK(api.dts_uhd_recover_sync(data + base, expected, expected, 0, &sync) == OOA_NEED_INPUT);
    sync_incomplete(&sync, 0, expected + 4);
    CHECK(api.dts_uhd_recover_sync(data + base, pos - base, expected, 0, &sync) == OOA_NEED_INPUT);
    sync_incomplete(&sync, splice - base, offsets[5] - offsets[4]);
    base += sync.offset;
    expected = expected > sync.offset ? expected - sync.offset : 0;
    CHECK(api.dts_uhd_recover_sync(data + base, sync.required_bytes, expected, 0, &sync) == OOA_OK);
    CHECK(base + sync.offset == splice);
    pbr_resume(reader, data, offsets, rate, 4, base + sync.offset, &sync);
    api.dts_destroy(reader);
}
#endif

static void pbr_stream(const char* dir, uint8_t* data, unsigned rate) {
    const uint32_t size = load(dir, rate == 48000 ? "objects-pbr.dtsuhd" : "objects-192000-pbr.dtsuhd", data);
    uint32_t offsets[9] = {0};
    for (unsigned packets = 0; packets <= 1; ++packets) {
        ooa_dts_reader* reader = create(packets ? OOA_ACCESS_UNIT : OOA_BYTE_STREAM);
        uint64_t current_epoch = epoch;
        for (unsigned au = 0; au < 8; ++au) {
            uint32_t next = offsets[au], used;
            ooa_frame* frame = NULL;
            ooa_status status;
            do {
                const uint32_t n = packets ? offsets[au + 1] - next : 1;
                CHECK(n && n <= size - next);
                status = api.dts_push(reader, data + next, n, &used, &frame);
                CHECK(used == n);
                next += used;
                if (status == OOA_NEED_INPUT) CHECK(!packets && !frame);
                if (!packets && next == size - 1) {
                    /* A nearly complete prefetch still needs the last byte. */
                    ooa_dts_reader* partial = NULL;
                    CHECK(api.dts_clone(reader, current_epoch + 1, &partial) == OOA_OK && partial);
                    pbr_finish(partial, rate, au, offsets[au], OOA_TRUNCATED);
                    api.dts_destroy(partial);
                }
            } while (status == OOA_NEED_INPUT);
            CHECK(status == OOA_OK && frame);
            offsets[au + 1] = next;
            pbr_frame(frame, au, 0, rate, current_epoch, offsets[au], next - offsets[au]);
            api.frame_release(frame);
            if (packets || au == 7) continue;

            /* Keep decoding from a snapshot. End the original stream at
               every prefix, including the last waiting and prefetch AUs. */
            ooa_dts_reader* copy = NULL;
            CHECK(api.dts_clone(reader, current_epoch + 1, &copy) == OOA_OK && copy);
            pbr_finish(reader, rate, au + 1, next, au < 3 ? OOA_TRUNCATED : OOA_END);
            if (au == 2 || au == 6) {
                CHECK(api.dts_reset(reader, epoch, start, origin) == OOA_OK);
                CHECK(api.dts_push(reader, data, offsets[1], &used, &frame) == OOA_OK && used == offsets[1]);
                pbr_frame(frame, 0, 0, rate, epoch, 0, used);
                api.frame_release(frame);
            }
            api.dts_destroy(reader);
            reader = copy;
            ++current_epoch;
        }
        CHECK(offsets[8] == size);
        pbr_finish(reader, rate, 8, size, OOA_END);
#if OOA_ABI_MINOR >= 99
        if (!packets && api.abi_minor >= 99) pbr_resync(reader, data, offsets, rate);
#endif
        pbr_preroll(reader, data, offsets, rate);
        api.dts_destroy(reader);
    }
#if OOA_ABI_MINOR >= 100
    if (api.abi_minor >= 100) pbr_loss(data, offsets, rate);
#endif
}
#endif

int main(int argc, char** argv) {
    CHECK(argc == 2 && ooa_get_api(1, 8, sizeof(api), &api) == OOA_OK);
    CHECK(supported(OOA_CAP_DTS_UHD_OBJECTS));
    static uint8_t data[capacity];
#if OOA_ABI_MINOR >= 99
    sync_search(argv[1], data);
#endif
#if OOA_ABI_MINOR >= 39
    if (api.abi_minor >= 39) {
        pbr_stream(argv[1], data, 48000);
        pbr_stream(argv[1], data, 192000);
    }
#endif
#if OOA_ABI_MINOR >= 38
    if (supported(OOA_CAP_SCENE_RENDER)) {
        level_contract();
        if (api.abi_minor >= 38) {
            distributed_levels(argv[1], data);
            compression(argv[1], data, 0);
            compression(argv[1], data, 1);
            programme_selection(argv[1], data);
        }
    }
#endif
#if OOA_ABI_MINOR >= 37
    if (api.abi_minor >= 37)
        indexed_stream(data, load(argv[1], "static.dtsuhd", data), 0, 7, static_frame);
#endif
#if OOA_ABI_MINOR >= 36
    adjustment_config();
    if (api.abi_minor >= 36) {
        dialogue(argv[1], data, 0);
        dialogue(argv[1], data, 1);
    }
#endif
#if OOA_ABI_MINOR >= 35
    if (api.abi_minor >= 35) {
        indexed_stream(data, load(argv[1], "geometry-screen.dtsuhd", data), 0, 4, geometry_frame);
        indexed_stream(data, load(argv[1], "geometry-radial.dtsuhd", data), OOA_DTS_SELECT_OBJECTS, 4, geometry_frame);
    }
#endif
#if OOA_ABI_MINOR >= 30
    general_mixes(argv[1], data);
#endif
#if OOA_ABI_MINOR >= 29
    new_points(argv[1], data);
    if (api.abi_minor >= 29) studios(argv[1], data);
#endif
#if OOA_ABI_MINOR >= 28
    presentations(argv[1], data);
    if (api.abi_minor >= 28) metadata_parts(argv[1], data);
#endif
#if OOA_ABI_MINOR >= 27
    scales(argv[1], data);
#endif
#if OOA_ABI_MINOR >= 26
    if (api.abi_minor >= 26) index_widths(argv[1], data);
#endif
#if OOA_ABI_MINOR >= 11
    if (api.abi_minor >= 11) selection(argv[1], data);
#endif
#if OOA_ABI_MINOR >= 10
    if (api.abi_minor >= 10) {
        CHECK(api.dts_clone);
        quad_rates(argv[1], data);
        checkpoints(argv[1], data);
    }
#endif
    for (enum route route = crossing; route <= surrounds; ++route) {
        const uint32_t size = load(argv[1], route == crossing ? "objects.dtsuhd" : "movement.dtsuhd", data);
        /* Movement has the same amount of XLL data in both packets. The
           sync frame's directory and metadata are 40 bytes, the next 24. */
        const uint32_t split = size / 2 + (route == surrounds ? 8 : 0);
        CHECK(split && split < size);
        packets(data, size, split, route);
        stream(data, size, split, route, 1);
        stream(data, size, split, route, size);
        if (route == surrounds) truncated_update(data, size, split);
        else {
            damaged_payload(data, split, OOA_BYTE_STREAM);
            damaged_payload(data, split, OOA_ACCESS_UNIT);
        }
    }
    return 0;
}
