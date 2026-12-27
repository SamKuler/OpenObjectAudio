// SPDX-License-Identifier: Apache-2.0
// C11 host selecting a logical DTS Express programme across physical asset reordering.
#include <ooa/ooa.h>

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define INIT(type) {.struct_size = sizeof(type)}

_Static_assert(OOA_DTS_SELECT_EXPRESS_PRESENTATION == 16384u, "ABI 1.24 presentation flag");

enum { units = 3, samples = 4096, single_bytes = 4096, pair_bytes = 8192, asset_bytes = single_bytes - 36 };
static ooa_api_v1 api;
static uint8_t stream[units * pair_bytes];
static ooa_frame* reference[2][units];

static void read_file(const char* path, uint8_t* bytes, size_t size) {
    FILE* file = fopen(path, "rb");
    CHECK(file && fread(bytes, 1, size, file) == size && fgetc(file) == EOF && !ferror(file));
    CHECK(fclose(file) == 0);
}

static ooa_dts_reader* create(const ooa_dts_config* cfg) {
    ooa_dts_reader* reader = NULL;
    CHECK(api.dts_create(cfg, &reader) == OOA_OK && reader);
    return reader;
}

static void reject(const ooa_dts_config* cfg, ooa_status expected) {
    ooa_dts_reader* reader = (void*)&api;
    CHECK(api.dts_create(cfg, &reader) == expected && !reader);
}

static void contract(ooa_dts_config cfg, unsigned enabled) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_DTS_DECODE,
                                  .required_flags = OOA_DTS_SELECT_EXPRESS_PRESENTATION};
    ooa_capability_info result = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &result) == OOA_OK && result.supported == enabled);
    query.required_flags |= OOA_DTS_NATIVE_EXPRESS;
    CHECK(api.query_capability(&query, &result) == OOA_UNSUPPORTED);
    if (!enabled) {
        reject(&cfg, OOA_UNSUPPORTED);
        return;
    }
    cfg.struct_size = offsetof(ooa_dts_config, express_presentation) + sizeof(uint32_t) - 1;
    reject(&cfg, OOA_ABI_MISMATCH);
    cfg.struct_size = sizeof(cfg);
    cfg.express_presentation = 8;
    reject(&cfg, OOA_INVALID_ARGUMENT);
    cfg.express_presentation = 0;
    cfg.presentation = OOA_DTS_UHD_OBJECTS;
    reject(&cfg, OOA_UNSUPPORTED);
}

static ooa_frame* packet(ooa_dts_reader* reader, const uint8_t* bytes, uint32_t size) {
    uint32_t used;
    ooa_frame* frame = NULL;
    CHECK(api.dts_push(reader, bytes, size, &used, &frame) == OOA_OK && frame && used == size);
    return frame;
}

static ooa_signal_view plane(const ooa_frame* frame, unsigned ch) {
    ooa_signal_view view = INIT(ooa_signal_view);
    CHECK(api.frame_signal(frame, ch, &view) == OOA_OK && view.samples);
    CHECK(view.sample_count == samples && view.sample_stride == 1);
    return view;
}

static void independent(const char* path, unsigned id) {
    // The selector may overlap uninitialized tail padding in an ABI 1.23 client.
    const ooa_dts_config legacy = {.struct_size = sizeof(legacy), .presentation = OOA_DTS_NATIVE_EXPRESS_V1,
                                    .express_presentation = UINT32_MAX};
    ooa_dts_reader* reader = create(&legacy);
    uint8_t bytes[units * single_bytes];
    read_file(path, bytes, sizeof(bytes));
    for (unsigned i = 0; i < units; ++i)
        reference[id][i] = packet(reader, bytes + i * single_bytes, single_bytes);
    api.dts_destroy(reader);
    // A cold first AU must differ from the next AU with filter history.
    CHECK(memcmp(plane(reference[id][0], 0).samples, plane(reference[id][1], 0).samples, samples * sizeof(float)));
}

static void verify(ooa_frame* frame, const ooa_dts_config* cfg, unsigned index, unsigned cut) {
    unsigned id = cfg->express_presentation;
#if OOA_ABI_MINOR >= 42
    if (cfg->required_flags & OOA_DTS_SELECT_EXSS_PRESENTATION) id = cfg->exss_presentation;
    const unsigned programme = id;
#endif
#if OOA_ABI_MINOR >= 40
    if (cfg->presentation == OOA_DTS_NATIVE_EXPRESS_STEREO_V1) id = 1; /* Independent stereo reference. */
#endif
    const unsigned channels = id ? 2 : 6;
    const uint32_t roles[] = {OOA_FRONT_LEFT, OOA_FRONT_RIGHT, OOA_CENTRE, OOA_LFE, OOA_SURROUND_LEFT, OOA_SURROUND_RIGHT};
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(index < units && api.frame_info(frame, &info) == OOA_OK);
    CHECK(info.epoch == cfg->epoch && info.access_unit == index - cut && info.sequence == index - cut);
    CHECK(info.start_sample == cfg->start_sample + (int64_t)(index - cut) * samples);
    CHECK(info.source_known && info.source_byte_offset == cfg->source_byte_offset + (index - cut) * pair_bytes);
    CHECK(info.sample_count == samples && info.sample_rate == 48000 && info.signal_count == channels);
    CHECK(info.scene_bound && info.base_decoded && info.intent == OOA_BASE_AUDIO && info.element_count == 1);
    ooa_dts_info details = INIT(ooa_dts_info);
    CHECK(api.dts_frame_info(frame, &details) == OOA_OK && details.profile == OOA_DTS_EXPRESS);
    CHECK(details.access_unit_bytes == pair_bytes && !details.compatibility_fallback);
#if OOA_ABI_MINOR >= 42
    if (api.abi_minor >= 42) {
        CHECK(details.exss.present && details.exss.presentation == programme && details.exss.asset == 1 - programme);
        // A partial selection record must remain entirely outside the written prefix.
        details.struct_size = offsetof(ooa_dts_info, exss) + sizeof(details.exss) - 1;
        details.exss.present = UINT32_MAX;
        CHECK(api.dts_frame_info(frame, &details) == OOA_OK && details.exss.present == UINT32_MAX &&
              details.written_size == offsetof(ooa_dts_info, exss));
    }
#endif
    ooa_element_view bed = INIT(ooa_element_view);
    CHECK(api.frame_element(frame, 0, &bed) == OOA_OK && bed.kind == OOA_DIRECT_SPEAKERS);
    CHECK(bed.signal_ids && bed.signal_count == channels && bed.speakers.data && bed.speakers.count == channels);
    for (unsigned c = 0; c < channels; ++c) {
        const ooa_speaker* speaker = (const void*)((const uint8_t*)bed.speakers.data + c * bed.speakers.stride);
        const ooa_signal_view got = plane(frame, c), want = plane(reference[id][index], c);
        CHECK(speaker->role == roles[c] && bed.signal_ids[c] == got.signal_id && got.signal_id == want.signal_id);
        CHECK(!memcmp(got.samples, want.samples, samples * sizeof(float)));
    }
    api.frame_release(frame);
}

static void packets(ooa_dts_config cfg) {
    ooa_dts_reader* reader = create(&cfg);
    for (unsigned i = 0; i < units; ++i)
        verify(packet(reader, stream + i * pair_bytes, pair_bytes), &cfg, i, 0);
    ooa_frame* frame = NULL;
    CHECK(api.dts_finish(reader, &frame) == OOA_END && !frame);

    // Keep the logical selector after reset and fork the warm decoder.
    cfg.epoch++;
    cfg.start_sample = 17;
    cfg.source_byte_offset += 101;
    CHECK(api.dts_reset(reader, cfg.epoch, cfg.start_sample, cfg.source_byte_offset) == OOA_OK);
    CHECK(api.dts_preroll(reader, stream, pair_bytes) == OOA_OK);
    ooa_dts_reader* copy = NULL;
    CHECK(api.dts_clone(reader, ++cfg.epoch, &copy) == OOA_OK && copy);
    api.dts_destroy(reader);
    CHECK(api.dts_preroll(copy, stream + pair_bytes, pair_bytes) == OOA_OK);
    verify(packet(copy, stream + 2 * pair_bytes, pair_bytes), &cfg, 2, 2);
    api.dts_destroy(copy);
}

static void split_stream(ooa_dts_config cfg) {
    cfg.input_mode = OOA_BYTE_STREAM;
    ooa_dts_reader* reader = create(&cfg);
    CHECK(api.dts_preroll(reader, stream, pair_bytes) == OOA_OK);
    uint32_t used, pos = pair_bytes + 19;
    ooa_frame* frame = NULL;
    CHECK(api.dts_push(reader, stream + pair_bytes, 19, &used, &frame) == OOA_NEED_INPUT && !frame && used == 19);
    ooa_dts_reader* copy = NULL;
    CHECK(api.dts_clone(reader, ++cfg.epoch, &copy) == OOA_OK && copy);
    CHECK(api.dts_finish(reader, &frame) == OOA_TRUNCATED && !frame);
    api.dts_destroy(reader);

    // Resume in the second header. A single push may include the next AU.
    unsigned i = 1;
    while (pos < sizeof(stream)) {
        const uint32_t n = pos == pair_bytes + 19 ? 1 : (uint32_t)sizeof(stream) - pos;
        const ooa_status status = api.dts_push(copy, stream + pos, n, &used, &frame);
        CHECK(used && used <= n);
        pos += used;
        if (status == OOA_NEED_INPUT) CHECK(!frame && used == n);
        else {
            CHECK(status == OOA_OK && frame);
            verify(frame, &cfg, i++, 1);
        }
    }
    while (i < units) {
        CHECK(api.dts_finish(copy, &frame) == OOA_OK && frame);
        verify(frame, &cfg, i++, 1);
    }
    CHECK(api.dts_finish(copy, &frame) == OOA_END && !frame);
    api.dts_destroy(copy);
}

static void isolation(ooa_dts_config cfg) {
    // In AU 1 the surround asset is last. Damage its inner checksum domain.
    uint8_t damaged[pair_bytes];
    memcpy(damaged, stream + pair_bytes, pair_bytes);
    damaged[pair_bytes - 1] ^= 1;
    ooa_dts_reader* reader = create(&cfg);
    verify(packet(reader, stream, pair_bytes), &cfg, 0, 0);
    if (cfg.express_presentation) {
        verify(packet(reader, damaged, pair_bytes), &cfg, 1, 0);
        verify(packet(reader, stream + 2 * pair_bytes, pair_bytes), &cfg, 2, 0);
    } else {
        ooa_frame* frame = NULL;
        uint32_t used;
        CHECK(api.dts_push(reader, damaged, pair_bytes, &used, &frame) == OOA_CORRUPT && !frame && used == pair_bytes);
        ooa_diagnostic diag = INIT(ooa_diagnostic);
        CHECK(api.dts_diagnostic(reader, &diag) == OOA_OK && diag.status == OOA_CORRUPT && diag.epoch == cfg.epoch);
        CHECK(diag.au_known && diag.access_unit == 1 && diag.sample_known && diag.sample == cfg.start_sample + samples);
        CHECK(diag.byte_known && diag.source_byte_offset == cfg.source_byte_offset + 2 * pair_bytes - asset_bytes);
        CHECK(api.dts_push(reader, stream, pair_bytes, &used, &frame) == OOA_INVALID_STATE && !used && !frame);
        cfg.epoch++;
        CHECK(api.dts_reset(reader, cfg.epoch, cfg.start_sample, cfg.source_byte_offset) == OOA_OK);
        verify(packet(reader, stream, pair_bytes), &cfg, 0, 0);
    }
    api.dts_destroy(reader);
}

#if OOA_ABI_MINOR >= 128
static void precision_contract(ooa_dts_config cfg, unsigned enabled) {
    ooa_capability_query query = {.struct_size = sizeof(query), .feature = OOA_CAP_DTS_DECODE,
                                  .required_flags = OOA_DTS_NATIVE_EXPRESS};
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &info) == OOA_OK && info.supported == enabled);
    cfg.required_flags = OOA_DTS_EXPRESS_LFE16;
    if (api.abi_minor < 128 || !info.supported) {
        reject(&cfg, OOA_UNSUPPORTED);
        return;
    }
    cfg.required_flags |= OOA_DTS_EXPRESS_LFE24;
    reject(&cfg, OOA_UNSUPPORTED);
    cfg.required_flags = OOA_DTS_EXPRESS_LFE16 | OOA_DTS_SELECT_EXSS_PRESENTATION | OOA_DTS_SELECT_EXPRESS_PRESENTATION;
    reject(&cfg, OOA_UNSUPPORTED);
    cfg.required_flags = OOA_DTS_EXPRESS_LFE16;
    cfg.presentation = OOA_DTS_NATIVE_EXPRESS_STEREO_V1;
    reject(&cfg, OOA_UNSUPPORTED);
    cfg.presentation = OOA_DTS_NATIVE_AUTO_V1;
    reject(&cfg, OOA_UNSUPPORTED);
}

static void selected_precision(ooa_dts_config cfg) {
    // The surround asset occupies slots 0, 1, 0. Change only its LBR
    // declaration to 16 bits. The ExSS ceiling and LFE data stay 24-bit.
    const unsigned header = pair_bytes - 2 * asset_bytes;
    for (unsigned i = 0; i < units; ++i) {
        const unsigned asset = i * pair_bytes + header + (i == 1 ? asset_bytes : 0);
        stream[asset + 10] &= 0xfe;
    }
    cfg.required_flags = OOA_DTS_SELECT_EXPRESS_PRESENTATION;
    cfg.express_presentation = 0;
    ooa_dts_reader* reader = create(&cfg);
    ooa_frame* frame = NULL;
    uint32_t used;
    CHECK(api.dts_push(reader, stream, pair_bytes, &used, &frame) == OOA_CORRUPT && !frame);
    api.dts_destroy(reader);

    // Compare all channels with the original 24-bit signal, including
    // after reset, preroll, and a clone taken in a partial ExSS header.
    cfg.required_flags |= OOA_DTS_EXPRESS_LFE24;
    packets(cfg);
    cfg.required_flags = OOA_DTS_SELECT_EXSS_PRESENTATION | OOA_DTS_EXPRESS_LFE24;
    cfg.express_presentation = UINT32_MAX;
    cfg.exss_presentation = 0;
    split_stream(cfg);
}
#endif

int main(int argc, char** argv) {
    CHECK((argc == 1 || argc == 4) && ooa_get_api(1, 24, sizeof(api), &api) == OOA_OK);
    ooa_dts_config cfg = {.struct_size = sizeof(cfg), .presentation = OOA_DTS_NATIVE_EXPRESS_V1,
                          .required_flags = OOA_DTS_SELECT_EXPRESS_PRESENTATION, .start_sample = -samples,
                          .epoch = UINT64_C(0x100000003), .source_byte_offset = UINT64_C(0x200000017)};
    contract(cfg, argc == 4);
#if OOA_ABI_MINOR >= 128
    precision_contract(cfg, argc == 4);
#endif
#if OOA_ABI_MINOR >= 40
    ooa_dts_config stereo = cfg;
    stereo.presentation = OOA_DTS_NATIVE_EXPRESS_STEREO_V1;
    if (api.abi_minor >= 40) contract(stereo, argc == 4);
#endif
    if (argc == 1) return 0;
    read_file(argv[1], stream, sizeof(stream));
    for (unsigned id = 0; id < 2; ++id) {
        independent(argv[2 + id], id);
        cfg.express_presentation = id;
        packets(cfg);
        split_stream(cfg);
        isolation(cfg);
#if OOA_ABI_MINOR >= 42
        if (api.abi_minor >= 42) {
            ooa_dts_config selected = cfg;
            selected.required_flags = OOA_DTS_SELECT_EXSS_PRESENTATION;
            selected.exss_presentation = id;
            selected.express_presentation = 1 - id;
            packets(selected);
            split_stream(selected);
        }
#endif
#if OOA_ABI_MINOR >= 40
        if (api.abi_minor >= 40 && id == 1) {
            packets(stereo);
            split_stream(stereo);
            // Programme 1 is ordinary stereo. Only programme 0 embeds a mix.
            stereo.express_presentation = 1;
            ooa_dts_reader* r = create(&stereo);
            uint32_t used;
            ooa_frame* out = NULL;
            CHECK(api.dts_push(r, stream, pair_bytes, &used, &out) == OOA_UNSUPPORTED && !out);
            api.dts_destroy(r);
        }
#endif
    }
    // A legal but absent index and a missing selector must not choose asset zero.
    for (unsigned selected = 0; selected < 2; ++selected) {
        cfg.required_flags = selected ? OOA_DTS_SELECT_EXPRESS_PRESENTATION : 0;
        cfg.express_presentation = selected ? 7 : 0;
        ooa_dts_reader* reader = create(&cfg);
        ooa_frame* frame = NULL;
        uint32_t used;
        CHECK(api.dts_push(reader, stream, pair_bytes, &used, &frame) == OOA_UNSUPPORTED && !frame);
        api.dts_destroy(reader);
    }
#if OOA_ABI_MINOR >= 128
    if (api.abi_minor >= 128) selected_precision(cfg);
#endif
    for (unsigned id = 0; id < 2; ++id)
        for (unsigned i = 0; i < units; ++i) api.frame_release(reference[id][i]);
    return 0;
}
