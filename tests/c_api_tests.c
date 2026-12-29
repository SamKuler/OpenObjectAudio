// SPDX-License-Identifier: Apache-2.0
#include <ooa/ooa.h>
#include <float.h>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(condition)                                                                                       \
    do {                                                                                                       \
        if (!(condition)) {                                                                                    \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                    \
            exit(1);                                                                                           \
        }                                                                                                      \
    } while (0)
#define INIT(type) {.struct_size = sizeof(type)}
/* ABI 1.5 names native algorithm 4; consumers of older headers pass its value. */
#if OOA_ABI_MINOR >= 5
#define ISF_916_APPROX OOA_NATIVE_RENDER_OOA_ISF_916_APPROX_V1
#else
#define ISF_916_APPROX 4u
#endif
#if OOA_ABI_MINOR >= 93
#define ISF_OVERLAP OOA_NATIVE_RENDER_OOA_ISF_OVERLAP_V1
#else
#define ISF_OVERLAP 5u
#endif
#if OOA_ABI_MINOR >= 92
#define LAYOUT_716 OOA_7_1_6
#define LAYOUT_914 OOA_9_1_4
#else
#define LAYOUT_716 11u
#define LAYOUT_914 12u
#endif
#define ARRAY(data)                                                                                            \
    (ooa_array) { data, (uint32_t)(sizeof(data) / sizeof((data)[0])), sizeof((data)[0]) }
static ooa_api_v1 api;

static int supports(uint32_t feature) {
    ooa_capability_query query = {sizeof(query), feature, 0};
    ooa_capability_info info = INIT(ooa_capability_info);
    CHECK(api.query_capability(&query, &info) == OOA_OK);
    return info.supported;
}

static void test_prefix(void) {
    unsigned char storage[sizeof(ooa_api_v1) + 16];
    size_t partial = offsetof(ooa_api_v1, decoder_create) + 3;
    memset(storage, 0xcc, sizeof(storage));
    CHECK(ooa_get_api(OOA_ABI_MAJOR, 0, (uint32_t)partial, storage) == OOA_OK);
    ooa_api_v1 copied = {0};
    memcpy(&copied, storage, partial);
    CHECK(copied.struct_size == partial && copied.written_size == offsetof(ooa_api_v1, decoder_create));
    /* A host built against an older header sees the newer, larger table's size. */
    CHECK(copied.required_size >= sizeof(copied) && copied.query_capability);
    for (size_t i = copied.written_size; i < sizeof(storage); ++i)
        CHECK(storage[i] == 0xcc);
#if OOA_ABI_MINOR >= 10
    /* ABI 1.9 ends at dts_frame_info. A capacity partway through a
       new entry must leave all bytes after the last whole pointer alone. */
    const size_t ends[] = {offsetof(ooa_api_v1, dts_clone), offsetof(ooa_api_v1, renderer_clone),
                           offsetof(ooa_api_v1, renderer_clone) + sizeof(api.renderer_clone),
#if OOA_ABI_MINOR >= 12
                           offsetof(ooa_api_v1, dts_preroll) + sizeof(api.dts_preroll),
#endif
#if OOA_ABI_MINOR >= 23
                           offsetof(ooa_api_v1, dts_ace_frame_info) + sizeof(api.dts_ace_frame_info),
#endif
#if OOA_ABI_MINOR >= 50
                           offsetof(ooa_api_v1, adm_serial_create) + sizeof(api.adm_serial_create),
                           offsetof(ooa_api_v1, adm_serial_destroy) + sizeof(api.adm_serial_destroy),
                           offsetof(ooa_api_v1, adm_serial_push) + sizeof(api.adm_serial_push),
                           offsetof(ooa_api_v1, adm_serial_read) + sizeof(api.adm_serial_read),
                           offsetof(ooa_api_v1, adm_serial_remaining) + sizeof(api.adm_serial_remaining),
                           offsetof(ooa_api_v1, adm_serial_reset) + sizeof(api.adm_serial_reset),
                           offsetof(ooa_api_v1, adm_serial_metadata) + sizeof(api.adm_serial_metadata),
                           offsetof(ooa_api_v1, adm_serial_change) + sizeof(api.adm_serial_change),
                           offsetof(ooa_api_v1, adm_serial_chunk_element) + sizeof(api.adm_serial_chunk_element),
#endif
#if OOA_ABI_MINOR >= 52
                           offsetof(ooa_api_v1, adm_file_transports) + sizeof(api.adm_file_transports),
#endif
#if OOA_ABI_MINOR >= 53
                           offsetof(ooa_api_v1, adm_reader_open_multi) + sizeof(api.adm_reader_open_multi),
                           offsetof(ooa_api_v1, adm_serial_read_multi) + sizeof(api.adm_serial_read_multi),
#endif
#if OOA_ABI_MINOR >= 54
                           offsetof(ooa_api_v1, adm_matrix_term) + sizeof(api.adm_matrix_term),
#endif
#if OOA_ABI_MINOR >= 55
                           offsetof(ooa_api_v1, adm_matrix_block) + sizeof(api.adm_matrix_block),
#endif
#if OOA_ABI_MINOR >= 57
                           offsetof(ooa_api_v1, adm_matrix_bus) + sizeof(api.adm_matrix_bus),
                           offsetof(ooa_api_v1, adm_matrix_bus_term) + sizeof(api.adm_matrix_bus_term),
                           offsetof(ooa_api_v1, adm_matrix_bus_block) + sizeof(api.adm_matrix_bus_block),
#endif
#if OOA_ABI_MINOR >= 60
                           offsetof(ooa_api_v1, adm_serial_write) + sizeof(api.adm_serial_write),
                           offsetof(ooa_api_v1, adm_serial_write_multi) + sizeof(api.adm_serial_write_multi),
                           offsetof(ooa_api_v1, adm_serial_pull) + sizeof(api.adm_serial_pull),
                           offsetof(ooa_api_v1, adm_serial_finish) + sizeof(api.adm_serial_finish),
#endif
#if OOA_ABI_MINOR >= 61
                           offsetof(ooa_api_v1, ac4_create) + sizeof(api.ac4_create),
                           offsetof(ooa_api_v1, ac4_destroy) + sizeof(api.ac4_destroy),
                           offsetof(ooa_api_v1, ac4_push) + sizeof(api.ac4_push),
                           offsetof(ooa_api_v1, ac4_finish) + sizeof(api.ac4_finish),
                           offsetof(ooa_api_v1, ac4_reset) + sizeof(api.ac4_reset),
                           offsetof(ooa_api_v1, ac4_diagnostic) + sizeof(api.ac4_diagnostic),
#endif
#if OOA_ABI_MINOR >= 63
                           offsetof(ooa_api_v1, mpegh_create) + sizeof(api.mpegh_create),
                           offsetof(ooa_api_v1, mpegh_destroy) + sizeof(api.mpegh_destroy),
                           offsetof(ooa_api_v1, mpegh_push) + sizeof(api.mpegh_push),
                           offsetof(ooa_api_v1, mpegh_finish) + sizeof(api.mpegh_finish),
                           offsetof(ooa_api_v1, mpegh_reset) + sizeof(api.mpegh_reset),
                           offsetof(ooa_api_v1, mpegh_diagnostic) + sizeof(api.mpegh_diagnostic),
#endif
#if OOA_ABI_MINOR >= 77
                           offsetof(ooa_api_v1, mpegh_interaction) + sizeof(api.mpegh_interaction),
                           offsetof(ooa_api_v1, mpegh_select) + sizeof(api.mpegh_select),
#endif
#if OOA_ABI_MINOR >= 80
                           offsetof(ooa_api_v1, ac4_point_gains) + sizeof(api.ac4_point_gains),
#endif
#if OOA_ABI_MINOR >= 82
                           offsetof(ooa_api_v1, ac4_divergence_gains) + sizeof(api.ac4_divergence_gains),
#endif
#if OOA_ABI_MINOR >= 86
                           offsetof(ooa_api_v1, ac4_playback_create) + sizeof(api.ac4_playback_create),
                           offsetof(ooa_api_v1, ac4_playback_destroy) + sizeof(api.ac4_playback_destroy),
                           offsetof(ooa_api_v1, ac4_playback_push) + sizeof(api.ac4_playback_push),
                           offsetof(ooa_api_v1, ac4_playback_finish) + sizeof(api.ac4_playback_finish),
                           offsetof(ooa_api_v1, ac4_playback_reset) + sizeof(api.ac4_playback_reset),
                           offsetof(ooa_api_v1, ac4_playback_diagnostic) + sizeof(api.ac4_playback_diagnostic),
                           offsetof(ooa_api_v1, ac4_playback_select) + sizeof(api.ac4_playback_select),
#endif
#if OOA_ABI_MINOR >= 90
                           offsetof(ooa_api_v1, ac4_width_gains) + sizeof(api.ac4_width_gains),
#endif
#if OOA_ABI_MINOR >= 91
                           offsetof(ooa_api_v1, ac4_anchor_gains) + sizeof(api.ac4_anchor_gains),
#endif
#if OOA_ABI_MINOR >= 99
                           offsetof(ooa_api_v1, dts_uhd_find_sync) + sizeof(api.dts_uhd_find_sync),
#endif
#if OOA_ABI_MINOR >= 100
                           offsetof(ooa_api_v1, dts_uhd_recover_sync) + sizeof(api.dts_uhd_recover_sync),
#endif
#if OOA_ABI_MINOR >= 104
                           offsetof(ooa_api_v1, truehd_feed_create) + sizeof(api.truehd_feed_create),
                           offsetof(ooa_api_v1, truehd_feed_destroy) + sizeof(api.truehd_feed_destroy),
                           offsetof(ooa_api_v1, truehd_feed_initialize) + sizeof(api.truehd_feed_initialize),
                           offsetof(ooa_api_v1, truehd_feed_schedule) + sizeof(api.truehd_feed_schedule),
                           offsetof(ooa_api_v1, truehd_feed_finish) + sizeof(api.truehd_feed_finish),
                           offsetof(ooa_api_v1, truehd_feed_next_request) + sizeof(api.truehd_feed_next_request),
                           offsetof(ooa_api_v1, truehd_feed_deliver) + sizeof(api.truehd_feed_deliver),
                           offsetof(ooa_api_v1, truehd_feed_fail) + sizeof(api.truehd_feed_fail),
                           offsetof(ooa_api_v1, truehd_feed_cancel) + sizeof(api.truehd_feed_cancel),
                           offsetof(ooa_api_v1, truehd_feed_drop_from) + sizeof(api.truehd_feed_drop_from),
                           offsetof(ooa_api_v1, truehd_feed_next_unit) + sizeof(api.truehd_feed_next_unit),
                           offsetof(ooa_api_v1, truehd_feed_info) + sizeof(api.truehd_feed_info),
#endif
#if OOA_ABI_MINOR >= 106
                           offsetof(ooa_api_v1, truehd_add_head_pose) + sizeof(api.truehd_add_head_pose),
#endif
#if OOA_ABI_MINOR >= 109
                           offsetof(ooa_api_v1, ac4_slot_gains) + sizeof(api.ac4_slot_gains),
#endif
#if OOA_ABI_MINOR >= 117
                           offsetof(ooa_api_v1, adm_serial_set_object_controls) + sizeof(api.adm_serial_set_object_controls),
#endif
#if OOA_ABI_MINOR >= 119
                           offsetof(ooa_api_v1, oar_set_speaker_target) + sizeof(api.oar_set_speaker_target),
#endif
#if OOA_ABI_MINOR >= 135
                           offsetof(ooa_api_v1, query_frame_render) + sizeof(api.query_frame_render),
#endif
    };
    for (size_t i = 0; i + 1 < sizeof(ends) / sizeof(ends[0]); ++i) {
        for (size_t cap = ends[i]; cap < ends[i + 1]; ++cap) {
            memset(storage, 0xcc, sizeof(storage));
            CHECK(ooa_get_api(1, 9, (uint32_t)cap, storage) == OOA_OK);
            memcpy(&copied, storage, ends[i]);
            CHECK(copied.written_size == ends[i] && copied.dts_frame_info == api.dts_frame_info);
            if (i) CHECK(copied.dts_clone == api.dts_clone);
            if (i >= 2) CHECK(copied.renderer_clone == api.renderer_clone);
#if OOA_ABI_MINOR >= 23
            if (i >= 3) CHECK(copied.dts_preroll == api.dts_preroll);
#endif
#if OOA_ABI_MINOR >= 53
            if (ends[i] >= offsetof(ooa_api_v1, adm_reader_open_multi))
                CHECK(copied.adm_file_transports == api.adm_file_transports);
            if (ends[i] >= offsetof(ooa_api_v1, adm_serial_read_multi))
                CHECK(copied.adm_reader_open_multi == api.adm_reader_open_multi);
#endif
#if OOA_ABI_MINOR >= 63
            if (ends[i] >= offsetof(ooa_api_v1, mpegh_create))
                CHECK(copied.ac4_diagnostic == api.ac4_diagnostic);
            if (ends[i] >= offsetof(ooa_api_v1, mpegh_destroy))
                CHECK(copied.mpegh_create == api.mpegh_create);
#endif
#if OOA_ABI_MINOR >= 77
            if (ends[i] >= offsetof(ooa_api_v1, mpegh_interaction))
                CHECK(copied.mpegh_diagnostic == api.mpegh_diagnostic);
            if (ends[i] >= offsetof(ooa_api_v1, mpegh_select))
                CHECK(copied.mpegh_interaction == api.mpegh_interaction);
#endif
#if OOA_ABI_MINOR >= 80
            if (ends[i] >= offsetof(ooa_api_v1, ac4_point_gains))
                CHECK(copied.mpegh_select == api.mpegh_select);
#endif
#if OOA_ABI_MINOR >= 82
            if (ends[i] >= offsetof(ooa_api_v1, ac4_divergence_gains))
                CHECK(copied.ac4_point_gains == api.ac4_point_gains);
#endif
#if OOA_ABI_MINOR >= 90
            if (ends[i] >= offsetof(ooa_api_v1, ac4_width_gains))
                CHECK(copied.ac4_playback_select == api.ac4_playback_select);
#endif
#if OOA_ABI_MINOR >= 91
            if (ends[i] >= offsetof(ooa_api_v1, ac4_anchor_gains))
                CHECK(copied.ac4_width_gains == api.ac4_width_gains);
#endif
#if OOA_ABI_MINOR >= 99
            if (ends[i] >= offsetof(ooa_api_v1, dts_uhd_find_sync))
                CHECK(copied.ac4_anchor_gains == api.ac4_anchor_gains);
#endif
#if OOA_ABI_MINOR >= 100
            if (ends[i] >= offsetof(ooa_api_v1, dts_uhd_recover_sync))
                CHECK(copied.dts_uhd_find_sync == api.dts_uhd_find_sync);
#endif
#if OOA_ABI_MINOR >= 106
            if (ends[i] >= offsetof(ooa_api_v1, truehd_add_head_pose))
                CHECK(copied.truehd_feed_info == api.truehd_feed_info);
#endif
#if OOA_ABI_MINOR >= 109
            if (ends[i] >= offsetof(ooa_api_v1, ac4_slot_gains))
                CHECK(copied.truehd_add_head_pose == api.truehd_add_head_pose);
#endif
#if OOA_ABI_MINOR >= 117
            if (ends[i] >= offsetof(ooa_api_v1, adm_serial_set_object_controls))
                CHECK(copied.ac4_slot_gains == api.ac4_slot_gains);
#endif
#if OOA_ABI_MINOR >= 119
            if (ends[i] >= offsetof(ooa_api_v1, oar_set_speaker_target))
                CHECK(copied.adm_serial_set_object_controls == api.adm_serial_set_object_controls);
#endif
#if OOA_ABI_MINOR >= 135
            if (ends[i] >= offsetof(ooa_api_v1, query_frame_render))
                CHECK(copied.oar_set_speaker_target == api.oar_set_speaker_target);
#endif
            for (size_t j = ends[i]; j < sizeof(storage); ++j) CHECK(storage[j] == 0xcc);
        }
    }
#endif
    memset(storage, 0xcc, sizeof(storage));
    CHECK(ooa_get_api(1, 0, sizeof(storage), storage) == OOA_OK);
    /* The library fills a larger buffer up to its own table, which a newer
       library makes longer than this header's; nothing beyond that. */
    uint32_t written = 0;
    memcpy(&written, storage + offsetof(ooa_api_v1, written_size), sizeof(written));
    CHECK(written >= sizeof(ooa_api_v1) && written <= sizeof(storage));
    for (size_t i = written; i < sizeof(storage); ++i)
        CHECK(storage[i] == 0xcc);
    CHECK(ooa_get_api(55, 0, sizeof(copied), &copied) == OOA_ABI_MISMATCH && !copied.query_capability);
    /* One minor beyond the library's own, which can be newer than this header. */
    CHECK(api.abi_minor >= OOA_ABI_MINOR &&
          ooa_get_api(1, api.abi_minor + 1, sizeof(copied), &copied) == OOA_ABI_MISMATCH &&
          !copied.renderer_create);

    ooa_capability_info info;
    memset(&info, 0xbf, sizeof(info));
    info.struct_size = offsetof(ooa_capability_info, library_version) + 1;
    ooa_capability_query query = {sizeof(query), OOA_CAP_REALTIME, 0};
    for (int i = 0; i < 2; i++) {
        CHECK(api.query_capability(&query, &info) == OOA_OK);
        CHECK(info.written_size == offsetof(ooa_capability_info, supported) + sizeof(info.supported));
        CHECK(!info.supported && info.required_size == sizeof(info));
        CHECK(*((unsigned char*)&info + offsetof(ooa_capability_info, library_version)) == 0xbf);
    }
    query.required_flags = 1;
    CHECK(api.query_capability(&query, &info) == OOA_UNSUPPORTED);
#if OOA_ABI_MINOR >= 83
    /* ABI 1.83 through 1.85 add capabilities that fit the 1.82 table and the
       original query and result prefixes through feature and supported. */
    const uint32_t end82 = offsetof(ooa_api_v1, ac4_divergence_gains) + sizeof(api.ac4_divergence_gains);
    CHECK(ooa_get_api(1, 82, end82, &copied) == OOA_OK && copied.written_size == end82);
    CHECK(copied.ac4_divergence_gains == api.ac4_divergence_gains);
    query.struct_size = offsetof(ooa_capability_query, required_flags);
    memset(&info, 0xbf, sizeof(info));
    info.struct_size = offsetof(ooa_capability_info, supported) + sizeof(info.supported);
#if OOA_ABI_MINOR >= 109
#if OOA_ABI_MINOR >= 112
#if OOA_ABI_MINOR >= 131
#if OOA_ABI_MINOR >= 132
#if OOA_ABI_MINOR >= 133
    const uint32_t last_feature = OOA_CAP_AC4_MAIN_GROUPS;
    CHECK(supports(OOA_CAP_AC4_MAIN_GROUPS) == supports(OOA_CAP_AC4_AJOC_MAIN));
#else
    const uint32_t last_feature = OOA_CAP_AC4_AJOC_MAIN;
#endif
    CHECK(supports(OOA_CAP_AC4_AJOC_MAIN) == supports(OOA_CAP_AC4_AJOC_SUBSTREAMS));
#else
    const uint32_t last_feature = OOA_CAP_AC4_AJOC_SUBSTREAMS;
#endif
    CHECK(supports(OOA_CAP_AC4_AJOC_SUBSTREAMS) == supports(OOA_CAP_AC4_AJOC_GROUP_TIMING));
#else
    const uint32_t last_feature = OOA_CAP_AC4_DISTRIBUTED_BEDS;
#endif
    CHECK(supports(OOA_CAP_AC4_DISTRIBUTED_BEDS) == supports(OOA_CAP_AC4_DIRECT_SLOTS));
#else
    const uint32_t last_feature = OOA_CAP_AC4_DIRECT_SLOTS;
#endif
    CHECK(api.ac4_slot_gains);
    CHECK(supports(OOA_CAP_AC4_AJOC_SLOTS) == supports(OOA_CAP_AC4_AJOC_ADAPTIVE_CORE));
    CHECK(supports(OOA_CAP_AC4_DIRECT_SLOTS) == supports(OOA_CAP_AC4_ASF));
#elif OOA_ABI_MINOR >= 108
    const uint32_t last_feature = OOA_CAP_MPEGH_FD_BED_DOWNMIX;
#elif OOA_ABI_MINOR >= 105
    const uint32_t last_feature = OOA_CAP_MPEGH_FD_FDP;
#elif OOA_ABI_MINOR >= 104
    const uint32_t last_feature = OOA_CAP_TRUEHD_SEGMENTS;
#elif OOA_ABI_MINOR >= 103
    const uint32_t last_feature = OOA_CAP_AC4_DIRECT_SUBSTREAMS;
#elif OOA_ABI_MINOR >= 102
    const uint32_t last_feature = OOA_CAP_AC4_DIRECT_LFE;
#elif OOA_ABI_MINOR >= 99
    const uint32_t last_feature = OOA_CAP_DTS_UHD_SYNC;
#elif OOA_ABI_MINOR >= 91
    const uint32_t last_feature = OOA_CAP_MPEGH_FD_HOA_SPATIAL_PREDICTION;
#elif OOA_ABI_MINOR >= 90
    const uint32_t last_feature = OOA_CAP_MPEGH_FD_HOA_CODEBOOK;
#elif OOA_ABI_MINOR >= 89
    const uint32_t last_feature = OOA_CAP_MPEGH_FD_HOA_HUFFMAN;
#elif OOA_ABI_MINOR >= 88
    const uint32_t last_feature = OOA_CAP_AC4_GROUPED_CHANNELS;
#elif OOA_ABI_MINOR >= 87
    const uint32_t last_feature = OOA_CAP_MPEGH_FD_HOA_VECTORS;
#elif OOA_ABI_MINOR >= 86
    const uint32_t last_feature = OOA_CAP_MPEGH_FD_HOA_VARIABLE;
#elif OOA_ABI_MINOR >= 85
    const uint32_t last_feature = OOA_CAP_AC4_PRESENTATION;
#elif OOA_ABI_MINOR >= 84
    const uint32_t last_feature = OOA_CAP_AC4_HFR;
#else
    const uint32_t last_feature = OOA_CAP_MPEGH_FD_HOA_DIRECTIONS;
#endif
    for (query.feature = OOA_CAP_MPEGH_FD_PREDICTION; query.feature <= last_feature; ++query.feature) {
        CHECK(copied.query_capability(&query, &info) == OOA_OK && info.written_size == info.struct_size);
        CHECK(info.supported == (uint32_t)supports(query.feature));
        CHECK(*((unsigned char*)&info + info.struct_size) == 0xbf);
    }
    query.feature = UINT32_MAX;
    CHECK(copied.query_capability(&query, &info) == OOA_UNSUPPORTED);
#endif
}

#if OOA_ABI_MINOR >= 3
static void test_iamf_capabilities(void) {
    CHECK(supports(OOA_CAP_IAMF_DECODE) == supports(OOA_CAP_OAR_RENDER));
    if (!supports(OOA_CAP_IAMF_DECODE)) {
        ooa_iamf_config config = INIT(ooa_iamf_config);
        ooa_iamf_reader* reader = (void*)1;
        CHECK(api.iamf_reader_create(&config, &reader) == OOA_UNSUPPORTED && !reader);
        ooa_probe_input in = INIT(ooa_probe_input);
        uint32_t count = 1;
        CHECK(api.iamf_presentations(&in, NULL, 0, &count) == OOA_UNSUPPORTED && count == 0);
        ooa_oar_config target = INIT(ooa_oar_config);
        target.target = OOA_STEREO;
        ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
        ooa_renderer* renderer = (void*)1;
        CHECK(api.oar_create(&target, NULL, &renderer, &diagnostic) == OOA_UNSUPPORTED && !renderer);
        CHECK(diagnostic.stage == OOA_STAGE_OAR_RENDER && diagnostic.status == OOA_UNSUPPORTED);
    }
}
#endif

static void test_native_profiles(void) {
    ooa_capability_query q = INIT(ooa_capability_query);
    ooa_capability_info info = INIT(ooa_capability_info);
    q.feature = OOA_CAP_OAMD_RENDER;
    CHECK(api.query_capability(&q, &info) == OOA_OK);
    const int native = info.supported;
    CHECK(!native || (info.native_render_profile_known &&
                      info.native_render_profile == OOA_NATIVE_RENDER_S420_S448_V2));
    ooa_render_config cfg = INIT(ooa_render_config);
    cfg.layout = OOA_5_1;
    cfg.sample_rate = 48000;
    cfg.profile = OOA_OAMD_PROFILE;
    ooa_renderer* renderer;
    if (!native) {
        cfg.layout = OOA_7_1_4;
        renderer = (void*)1;
        CHECK(api.renderer_create(&cfg, &renderer) == OOA_UNSUPPORTED && !renderer);
        cfg.layout = OOA_5_1;
    }
    q.struct_size = offsetof(ooa_capability_query, native_profile_known);
    cfg.struct_size = offsetof(ooa_render_config, native_profile_known);
    q.native_profile_known = cfg.native_profile_known = 1;
    q.native_profile = cfg.native_profile = OOA_NATIVE_RENDER_OOA_ISF_REFERENCE_V1;
    CHECK(api.query_capability(&q, &info) == OOA_OK && info.supported == native);
    if (native) {
        CHECK(info.native_render_profile_known && info.native_render_profile == OOA_NATIVE_RENDER_S420_S448_V2);
        CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK && renderer);
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_drain(renderer, &result) == OOA_END && result.native_profile_known &&
              result.native_profile == OOA_NATIVE_RENDER_S420_S448_V2);
        api.renderer_destroy(renderer);
    }
    q.struct_size = sizeof(q);
    cfg.struct_size = sizeof(cfg);
    const uint32_t ids[] = {OOA_NATIVE_RENDER_S420_S448_V2, OOA_NATIVE_RENDER_OOA_ROOM_V1,
                            OOA_NATIVE_RENDER_OOA_ISF_REFERENCE_V1, ISF_916_APPROX, ISF_OVERLAP,
                            OOA_NATIVE_RENDER_S420_S448_V1, UINT32_MAX};
    const uint32_t last_profile = api.abi_minor >= 93 ? ISF_OVERLAP : ISF_916_APPROX;
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
        q.native_profile = cfg.native_profile = ids[i];
        CHECK(api.query_capability(&q, &info) == OOA_OK && info.native_render_profile_known &&
              info.native_render_profile == ids[i] &&
              info.supported == (native && ids[i] >= OOA_NATIVE_RENDER_S420_S448_V2 && ids[i] <= last_profile));
        renderer = (void*)1;
        if (info.supported) {
            CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK && renderer);
            ooa_render_result result = INIT(ooa_render_result);
            CHECK(api.renderer_drain(renderer, &result) == OOA_END && result.native_profile_known &&
                  result.native_profile == ids[i]);
            api.renderer_destroy(renderer);
        } else
            CHECK(api.renderer_create(&cfg, &renderer) == OOA_UNSUPPORTED && !renderer);
    }
    cfg.profile = OOA_SCENE_PROFILE;
    q.feature = OOA_CAP_SCENE_RENDER;
    CHECK(api.query_capability(&q, &info) == OOA_UNSUPPORTED);
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_UNSUPPORTED && !renderer);
    q.native_profile_known = cfg.native_profile_known = 2;
    CHECK(api.query_capability(&q, &info) == OOA_INVALID_ARGUMENT);
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_INVALID_ARGUMENT && !renderer);
    q.native_profile_known = cfg.native_profile_known = 1;
    q.struct_size = offsetof(ooa_capability_query, native_profile) + 3;
    cfg.struct_size = offsetof(ooa_render_config, native_profile) + 3;
    info.native_render_profile = 909;
    CHECK(api.query_capability(&q, &info) == OOA_ABI_MISMATCH && info.native_render_profile == 909);
    CHECK(api.renderer_create(&cfg, &renderer) == OOA_ABI_MISMATCH && !renderer);
}

static void read_fixture(const char* fixture, unsigned char* data, size_t size) {
    FILE* file = fopen(fixture, "rb");
    CHECK(file && fread(data, 1, size, file) == size && fgetc(file) == EOF);
    fclose(file);
}

static void update_eac3_crc(unsigned char* bytes, size_t count) {
    uint16_t crc = 0;
    for (size_t i = 2; i < count - 2; ++i) {
        crc ^= (uint16_t)(bytes[i] << 8);
        for (int bit = 0; bit < 8; ++bit)
            crc = (uint16_t)((crc << 1) ^ ((crc & 0x8000) ? 0x8005 : 0));
    }
    bytes[count - 2] = (unsigned char)(crc >> 8);
    bytes[count - 1] = (unsigned char)crc;
}

static void test_native_7_1_4_pcm(const ooa_frame* frame, const ooa_frame_info* info,
                                  const ooa_signal_view* signal) {
    static const struct {
        uint32_t role;
        double azimuth, elevation;
        double gain;
    } speakers[] = {
        /* SR3.1.0.0 to 704, M2. LFE and the four heights have no M2 send. */
        {OOA_FRONT_LEFT, 30, 0, 0.4477916727},
        {OOA_FRONT_RIGHT, -30, 0, -0.3872392437},
        {OOA_CENTRE, 0, 0, -0.05642524758},
        {OOA_LFE, 0, 0, 0},
        {OOA_SIDE_LEFT, 90, 0, 0.5337829194},
        {OOA_SIDE_RIGHT, -90, 0, -0.1509235218},
        {OOA_REAR_LEFT, 135, 0, 0.6927342562},
        {OOA_REAR_RIGHT, -135, 0, 0.2103460729},
        {OOA_TOP_FRONT_LEFT, 30, 30, 0},
        {OOA_TOP_FRONT_RIGHT, -30, 30, 0},
        {OOA_TOP_REAR_LEFT, 135, 30, 0},
        {OOA_TOP_REAR_RIGHT, -135, 30, 0},
    };
    enum { channels = sizeof(speakers) / sizeof(speakers[0]), frames = 1536, stride = 2 };
    ooa_render_config config = INIT(ooa_render_config);
    config.epoch = info->epoch;
    config.sample_rate = info->sample_rate;
    config.layout = OOA_7_1_4;
    config.profile = OOA_OAMD_PROFILE;
    const uint32_t profiles[] = {
        OOA_NATIVE_RENDER_S420_S448_V2, OOA_NATIVE_RENDER_S420_S448_V2, OOA_NATIVE_RENDER_OOA_ROOM_V1,
        OOA_NATIVE_RENDER_OOA_ISF_REFERENCE_V1, ISF_916_APPROX,
    };
    float storage[channels][stride * frames], *planes[channels];
    uint32_t strides[channels];
    for (uint32_t ch = 0; ch < channels; ++ch) {
        planes[ch] = storage[ch];
        strides[ch] = stride;
    }
    double worst = 0, peak = 0;
    for (size_t p = 0; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
        config.native_profile_known = p != 0;
        config.native_profile = profiles[p];
        ooa_renderer* renderer = NULL;
        CHECK(api.renderer_create(&config, &renderer) == OOA_OK && renderer);
        for (uint32_t ch = 0; ch < channels; ++ch) {
            ooa_speaker_view view = INIT(ooa_speaker_view);
            CHECK(api.renderer_speaker(renderer, ch, &view) == OOA_OK);
            CHECK(view.speaker.role == speakers[ch].role && view.speaker.custom_id == 0);
            CHECK(view.speaker.position_known == (view.speaker.role != OOA_LFE));
            if (view.speaker.position_known)
                CHECK(view.speaker.azimuth == speakers[ch].azimuth && view.speaker.elevation == speakers[ch].elevation &&
                      view.speaker.distance == 1);
            for (unsigned n = 0; n < stride * frames; ++n)
                storage[ch][n] = 438;
        }
        ooa_speaker_view end = INIT(ooa_speaker_view);
        CHECK(api.renderer_speaker(renderer, channels, &end) == OOA_INVALID_ARGUMENT);
        ooa_audio_buffer buffer = {sizeof(buffer), channels - 1, frames, planes, strides};
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_INVALID_ARGUMENT);
        buffer.channel_count = channels;
        buffer.frame_capacity = frames - 1;
        CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_BUFFER_TOO_SMALL &&
              result.required_frames == frames && !result.output_frames && !result.committed_frames);
        for (uint32_t ch = 0; ch < channels; ++ch)
            for (unsigned n = 0; n < stride * frames; ++n)
                CHECK(storage[ch][n] == 438);
        buffer.frame_capacity = frames;
        CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK);
        CHECK(result.native_profile_known && result.native_profile == profiles[p] &&
              result.required_frames == frames && result.committed_frames == frames && result.output_frames == frames &&
              result.start_sample == info->start_sample && result.epoch == info->epoch && !result.delay_samples &&
              result.codec_valid.begin_known == info->codec_valid.begin_known &&
              result.codec_valid.end_known == info->codec_valid.end_known &&
              result.codec_valid.begin == info->codec_valid.begin && result.codec_valid.end == info->codec_valid.end &&
              result.filter_tail == info->filter_tail);
        int positive = 0, negative = 0;
        for (uint32_t ch = 0; ch < channels; ++ch) {
            for (uint64_t n = 0; n < frames; ++n) {
                CHECK(storage[ch][n * stride + 1] == 438);
                const double source = signal->samples[n * signal->sample_stride];
                const int64_t time = info->start_sample + (int64_t)n;
                const double ramp = time < 0 ? 0 : (time < 7 ? (time + 1) / 8.0 : 1);
                const double sample = storage[ch][n * stride];
                const double error = fabs(sample - source * speakers[ch].gain * ramp);
                CHECK(error < 2e-6);
                worst = fmax(worst, error);
                peak = fmax(peak, fabs(sample));
                if (ch == 0) {
                    positive |= sample > .01;
                    negative |= sample < -.01;
                }
            }
        }
        CHECK(positive && negative);
        api.renderer_destroy(renderer);
    }
    printf("7.1.4 C API: %d planes x %d frames, max PCM error %.9g, peak %.9g\n", channels, frames, worst, peak);
}

/* SR3.1.0.0 M2 has same-sign front and side coefficients on each side.
   Profile 4 preserves the 704 row. Profile 5 also feeds both wides. */
static void test_native_9_1_6_pcm(const ooa_frame* frame, const ooa_frame_info* info,
                                  const ooa_signal_view* signal) {
    enum { channels = 16, frames = 1536 };
    static const struct {
        uint32_t profile;
        double gains[channels];
    } cases[] = {
        {ISF_916_APPROX, {0.4477916727, -0.3872392437, -0.05642524758, 0, 0.5337829194, -0.1509235218,
                          0.6927342562, 0.2103460729}},
        {ISF_OVERLAP, {0.3162648348, -0.3679819717, -0.05642524758, 0, 0.3778840738, -0.0470015349,
                       0.6927342562, 0.2103460729, 0.4925665115, -0.1873826714}},
    };
    ooa_render_config config = INIT(ooa_render_config);
    config.epoch = info->epoch;
    config.sample_rate = info->sample_rate;
    config.layout = OOA_9_1_6;
    config.profile = OOA_OAMD_PROFILE;
    config.native_profile_known = 1;
    static float storage[channels][frames];
    float* planes[channels];
    for (uint32_t ch = 0; ch < channels; ++ch)
        planes[ch] = storage[ch];
    ooa_audio_buffer buffer = {sizeof(buffer), channels, frames, planes, NULL};
    const uint32_t refused[] = {OOA_NATIVE_RENDER_S420_S448_V2, OOA_NATIVE_RENDER_OOA_ROOM_V1,
                                OOA_NATIVE_RENDER_OOA_ISF_REFERENCE_V1};
    for (size_t p = 0; p < sizeof(refused) / sizeof(refused[0]); ++p) {
        config.native_profile = refused[p];
#if OOA_ABI_MINOR >= 135
        for (uint32_t mode = OOA_TRY_PROCESS; mode <= OOA_TRY_PREPARE; ++mode) {
            ooa_frame_render_query q = {sizeof(q), mode, &config, NULL};
            ooa_frame_render_info a = INIT(ooa_frame_render_info);
            CHECK(api.query_frame_render(frame, &q, &a) == OOA_OK && a.support == OOA_SUPPORT_NO &&
                  a.status == OOA_UNSUPPORTED && a.stage == OOA_STAGE_OAMD_RENDER && a.slot_known &&
                  a.slot_index == 1 && !a.channel_count);
        }
#endif
        ooa_renderer* renderer = NULL;
        CHECK(api.renderer_create(&config, &renderer) == OOA_OK && renderer);
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_UNSUPPORTED && !result.output_frames);
        ooa_diagnostic diagnostic = INIT(ooa_diagnostic);
        CHECK(api.renderer_diagnostic(renderer, &diagnostic) == OOA_OK && diagnostic.status == OOA_UNSUPPORTED &&
              diagnostic.stage == OOA_STAGE_OAMD_RENDER && diagnostic.slot_known && diagnostic.slot_index == 1);
        api.renderer_destroy(renderer);
    }
    for (size_t p = 0; p < sizeof(cases) / sizeof(cases[0]); ++p) {
        if (cases[p].profile == ISF_OVERLAP && api.abi_minor < 93) continue;
        config.native_profile = cases[p].profile;
        const double* gains = cases[p].gains;
#if OOA_ABI_MINOR >= 135
        for (uint32_t mode = OOA_TRY_PROCESS; mode <= OOA_TRY_PREPARE; ++mode) {
            ooa_frame_render_query q = {sizeof(q), mode, &config, NULL};
            ooa_frame_render_info a = INIT(ooa_frame_render_info);
            CHECK(api.query_frame_render(frame, &q, &a) == OOA_OK && a.support == OOA_SUPPORT_YES &&
                  a.status == OOA_OK && a.channel_count == channels && a.native_profile_known &&
                  a.native_profile == config.native_profile);
        }
#endif
        ooa_renderer* renderer = NULL;
        CHECK(api.renderer_create(&config, &renderer) == OOA_OK && renderer);
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(renderer, frame, &buffer, &result) == OOA_OK && result.native_profile_known &&
              result.native_profile == cases[p].profile && result.output_frames == frames &&
              result.start_sample == info->start_sample);
        double worst = 0, peak = 0;
        for (uint32_t ch = 0; ch < channels; ++ch) {
            for (uint64_t n = 0; n < frames; ++n) {
                const double source = signal->samples[n * signal->sample_stride];
                const int64_t time = info->start_sample + (int64_t)n;
                const double ramp = time < 0 ? 0 : (time < 7 ? (time + 1) / 8.0 : 1);
                const double sample = storage[ch][n];
                if (gains[ch] == 0)
                    CHECK(sample == 0);
                const double error = fabs(sample - source * gains[ch] * ramp);
                CHECK(error < 2e-6);
                worst = fmax(worst, error);
                peak = fmax(peak, fabs(sample));
            }
        }
        CHECK(peak > .01);
        api.renderer_destroy(renderer);
        printf("9.1.6 ISF profile %u: %d planes x %d frames, max PCM error %.9g, peak %.9g\n",
               cases[p].profile, channels, frames, worst, peak);
    }
}

static void test_native_isf_pcm(const char* room) {
    if (!supports(OOA_CAP_DECODE) || !supports(OOA_CAP_JOC) || !supports(OOA_CAP_ISF))
        return;

    /* Authored EMDF with OAMD SR3.1.0.0 and a -6 dB centre trim. Only M2
       is active, with a unity object gain and a 7-sample ramp at sample zero.
       JOC cfg0 reconstructs M2 from the front-left downmix channel.
       Both payloads use the same TS 103 420 Table 56 group. */
    const unsigned char emdf[] = {
        0x58, 0x38, 0x00, 0x32, 0x1a, 0xcc, 0x80, 0x20, 0x01, 0x80, 0x31, 0x01,
        0x0a, 0x00, 0x03, 0x00, 0x7c, 0x2a, 0x0b, 0x40, 0x80, 0xc0, 0x18, 0x03,
        0x00, 0x60, 0x0c, 0x01, 0x80, 0x30, 0x06, 0x00, 0xc0, 0x03, 0x8c, 0x80,
        0x20, 0x00, 0xc0, 0x0c, 0x40, 0x00, 0x10, 0x10, 0x10, 0x10, 0x00, 0xae,
        0x00, 0x00, 0x00, 0x14, 0x00, 0x00,
    };
    enum { room_bytes = 432, coded_bytes = 384, frames = 1536 };
    unsigned char data[coded_bytes + sizeof(emdf) + 4];
    read_fixture(room, data, room_bytes);
    memcpy(data + coded_bytes, emdf, sizeof(emdf));
    const unsigned frame_size = sizeof(data) / 2 - 1;
    data[2] = (unsigned char)((data[2] & 0xf8u) | (frame_size >> 8));
    data[3] = (unsigned char)frame_size;
    const unsigned aux_footer = (sizeof(emdf) * 8 << 2) | 2;
    data[sizeof(data) - 4] = (unsigned char)(aux_footer >> 8);
    data[sizeof(data) - 3] = (unsigned char)aux_footer;
    update_eac3_crc(data, sizeof(data));

    ooa_decoder_config decoder_config = INIT(ooa_decoder_config);
    decoder_config.intent = OOA_COMPLETE_SCENE;
    ooa_decoder* decoder = NULL;
    CHECK(api.decoder_create(&decoder_config, &decoder) == OOA_OK && decoder);
    ooa_input input = INIT(ooa_input);
    input.bytes = data;
    input.byte_count = sizeof(data);
    uint64_t consumed = 0;
    CHECK(api.decoder_push(decoder, &input, &consumed) == OOA_OK && consumed == sizeof(data));
    ooa_frame* frame = NULL;
    CHECK(api.decoder_receive(decoder, &frame) == OOA_CONFIG_CHANGED && !frame);
    ooa_stream_config pending = INIT(ooa_stream_config);
    CHECK(api.decoder_pending_config(decoder, &pending) == OOA_OK);
    CHECK(api.decoder_accept_config(decoder, pending.config_id, 0) == OOA_OK);
    CHECK(api.decoder_receive(decoder, &frame) == OOA_OK && frame);
    api.decoder_destroy(decoder);

    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.scene_bound && info.signals_reconstructed &&
          info.profile == OOA_OAMD_PROFILE && info.sample_count == frames && info.signal_count == 4 &&
          info.codec_valid.begin_known && info.codec_valid.end_known && info.codec_valid.end == frames);
    uint64_t signal_id = 0;
    for (uint32_t i = 0; i < info.element_count; ++i) {
        ooa_element_view element = INIT(ooa_element_view);
        CHECK(api.frame_element(frame, i, &element) == OOA_OK);
        if (element.kind == OOA_OAMD_ISF && element.isf_format == 0 && element.isf_ring == 0 && element.isf_number == 2) {
            CHECK(element.signal_count == 1);
            signal_id = element.signal_ids[0];
        }
    }
    CHECK(signal_id);
    ooa_signal_view signal = INIT(ooa_signal_view);
    for (uint32_t i = 0; i < info.signal_count; ++i) {
        CHECK(api.frame_signal(frame, i, &signal) == OOA_OK);
        if (signal.signal_id == signal_id)
            break;
    }
    CHECK(signal.signal_id == signal_id && signal.samples && signal.sample_count == frames);

    ooa_render_config config = INIT(ooa_render_config);
    config.epoch = info.epoch;
    config.sample_rate = info.sample_rate;
    config.layout = OOA_STEREO;
    config.profile = OOA_OAMD_PROFILE;
    config.native_profile_known = 1;
    float samples[2][frames], *planes[] = {samples[0], samples[1]};
    ooa_audio_buffer buffer = {sizeof(buffer), 2, frames, planes, NULL};
    ooa_render_result result = INIT(ooa_render_result);
    const uint32_t profiles[] = {
        OOA_NATIVE_RENDER_S420_S448_V2, OOA_NATIVE_RENDER_OOA_ROOM_V1, OOA_NATIVE_RENDER_OOA_ISF_REFERENCE_V1,
        ISF_916_APPROX,
    };
    /* Annex A.2.1 M2 stereo row. The residual centre term on each plane is
       -0.056425247341394424 * (10^(-6/20) - 1) / sqrt(2). */
    const double coefficients[][2] = {
        {1.3069385290145874, -0.17469273507595062},
        {1.326840497478528, -0.15479076661201008},
    };
    for (size_t p = 0; p < sizeof(profiles) / sizeof(profiles[0]); ++p) {
        config.native_profile = profiles[p];
        ooa_renderer* renderer = NULL;
        CHECK(api.renderer_create(&config, &renderer) == OOA_OK && renderer);
        const ooa_status status = api.renderer_process(renderer, frame, &buffer, &result);
        CHECK(result.native_profile_known && result.native_profile == profiles[p]);
        if (profiles[p] == OOA_NATIVE_RENDER_OOA_ROOM_V1) {
            CHECK(status == OOA_UNSUPPORTED && !result.output_frames);
        } else {
            CHECK(status == OOA_OK && result.output_frames == frames && result.committed_frames == frames &&
                  result.start_sample == info.start_sample && result.epoch == info.epoch);
            /* The 9.1.6 approximation renders other targets as ISF reference v1. */
            const double* gains = coefficients[profiles[p] == OOA_NATIVE_RENDER_OOA_ISF_REFERENCE_V1 ||
                                               profiles[p] == ISF_916_APPROX];
            double peak = 0;
            for (uint64_t i = info.codec_valid.begin; i < info.codec_valid.end; ++i) {
                if (info.start_sample + (int64_t)i < 7)
                    continue;
                const double source = signal.samples[i * signal.sample_stride];
                const double magnitude = fabs(source);
                if (magnitude > peak)
                    peak = magnitude;
                for (unsigned ch = 0; ch < 2; ++ch)
                    CHECK(fabs(samples[ch][i] - source * gains[ch]) < 2e-6);
            }
            CHECK(peak > 0.01);
        }
        api.renderer_destroy(renderer);
    }
    test_native_7_1_4_pcm(frame, &info, &signal);
    test_native_9_1_6_pcm(frame, &info, &signal);
    api.frame_release(frame);
}

static void test_decoder(const char* fixture) {
    unsigned char data[128];
    read_fixture(fixture, data, sizeof(data));
    ooa_decoder_config config = INIT(ooa_decoder_config);
    config.intent = OOA_BASE_AUDIO;
    config.epoch = 15;
    ooa_decoder* dec = (void*)1;
    if (!supports(OOA_CAP_DECODE)) {
        CHECK(api.decoder_create(&config, &dec) == OOA_UNSUPPORTED && !dec);
        return;
    }
    CHECK(api.decoder_create(&config, &dec) == OOA_OK);
    ooa_frame* frame = (void*)1;
    CHECK(api.decoder_receive(dec, &frame) == OOA_NEED_INPUT && !frame);
    ooa_input input = INIT(ooa_input);
    input.bytes = data;
    input.byte_count = sizeof(data);
    input.epoch = 15;
    input.offset_known = 1;
    input.source_byte_offset = 291;
    input.pts = (ooa_time){-1, {2, 1000}, 1, 0};
    input.dts = (ooa_time){-7, {1, 1000}, 1, 0};
    uint64_t consumed = 7;
    input.pts.time_base.den = 0;
    CHECK(api.decoder_push(dec, &input, &consumed) == OOA_INVALID_ARGUMENT && consumed == 0);
    input.pts.time_base.den = 1000;
    CHECK(api.decoder_push(dec, &input, &consumed) == OOA_OK && consumed == sizeof(data));
    memset(data, 0, sizeof(data));
    CHECK(api.decoder_finish(dec) == OOA_OK);
    CHECK(api.decoder_receive(dec, &frame) == OOA_CONFIG_CHANGED && !frame);
    ooa_stream_config pending = INIT(ooa_stream_config);
    CHECK(api.decoder_pending_config(dec, &pending) == OOA_OK && pending.sample_rate == 48000);
    CHECK(pending.speakers.count == 1 && ((const ooa_speaker*)pending.speakers.data)->role == OOA_CENTRE);
    CHECK(api.decoder_accept_config(dec, pending.config_id + 8, 15) == OOA_INVALID_ARGUMENT);
    CHECK(api.decoder_receive(dec, &frame) == OOA_CONFIG_CHANGED && !frame);
    CHECK(api.decoder_accept_config(dec, pending.config_id, 15) == OOA_OK);
    CHECK(api.decoder_receive(dec, &frame) == OOA_OK && frame);
    ooa_frame* empty = (void*)1;
    CHECK(api.decoder_receive(dec, &empty) == OOA_END && !empty);
    CHECK(api.decoder_reset(dec, 33) == OOA_OK && api.decoder_receive(dec, &empty) == OOA_NEED_INPUT);
    api.frame_retain(frame);
    api.decoder_destroy(dec);
    api.frame_release(frame);
    ooa_frame_info info = INIT(ooa_frame_info);
    CHECK(api.frame_info(frame, &info) == OOA_OK && info.sample_count == 1536 && info.epoch == 15);
    CHECK(info.source_byte_offset == 291 && info.dts.valid && info.dts.ticks == -7 && info.pts.valid);
    CHECK(!info.codec_valid.begin_known && !info.codec_valid.end_known && info.blob_count >= 1);
    ooa_signal_view signal = INIT(ooa_signal_view);
    CHECK(api.frame_signal(frame, 0, &signal) == OOA_OK && signal.samples && signal.sample_count == 1536);
    int positive = 0, negative = 0;
    for (uint32_t i = 0; i < 1536; i++) {
        positive |= signal.samples[i] > 0;
        negative |= signal.samples[i] < 0;
    }
    CHECK(positive && negative);
    ooa_blob_view blob = INIT(ooa_blob_view);
    CHECK(api.frame_blob(frame, 0, &blob) == OOA_OK && blob.source_byte_offset == 291 && blob.bit_count > 0);
    if (supports(OOA_CAP_SCENE_RENDER)) {
        ooa_render_config cfg = INIT(ooa_render_config);
        cfg.epoch = 15;
        cfg.sample_rate = 48000;
        cfg.layout = OOA_5_1;
        ooa_renderer* r = NULL;
        CHECK(api.renderer_create(&cfg, &r) == OOA_OK);
        float storage[6][1536], *planes[6];
        for (int ch = 0; ch < 6; ch++)
            planes[ch] = storage[ch];
        ooa_audio_buffer b = {sizeof(b), 6, 1536, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(r, frame, &b, &result) == OOA_OK && result.output_frames == 1536);
        for (uint32_t ch = 0; ch < 6; ch++) {
            ooa_speaker_view speaker = INIT(ooa_speaker_view);
            CHECK(api.renderer_speaker(r, ch, &speaker) == OOA_OK);
            for (uint32_t i = 0; i < 1536; i++)
                CHECK(storage[ch][i] == (speaker.speaker.role == OOA_CENTRE ? signal.samples[i] : 0));
        }
        api.renderer_destroy(r);
    }
    api.frame_release(frame);
}

static void test_programme_selection(const char* mono, const char* room) {
    if (!supports(OOA_CAP_DECODE))
        return;

    enum { core_bytes = 128, room_bytes = 432, source_offset = 1903 };
    unsigned char data[core_bytes + room_bytes];
    read_fixture(mono, data, core_bytes);
    unsigned char* second = data + core_bytes;
    read_fixture(room, second, room_bytes);
    /* Author the second syncframe as independent ID 1, including its CRC. */
    second[2] = (unsigned char)((second[2] & ~0x38u) | 0x08u);
    update_eac3_crc(second, room_bytes);

    for (uint32_t source = 0; source < 2; ++source) {
        ooa_decoder_config config = INIT(ooa_decoder_config);
        config.intent = OOA_BASE_AUDIO;
        config.presentation_source_id = 1;
        if (!source)
            config.struct_size = offsetof(ooa_decoder_config, presentation_source_id);
        ooa_decoder* decoder = NULL;
        CHECK(api.decoder_create(&config, &decoder) == OOA_OK && decoder);

        ooa_input input = INIT(ooa_input);
        input.bytes = data;
        input.byte_count = sizeof(data);
        input.offset_known = 1;
        input.source_byte_offset = source_offset;
        input.pts = (ooa_time){-431, {1, 48000}, 1, 0};
        input.dts = (ooa_time){-509, {1, 48000}, 1, 0};
        uint64_t consumed = 0;
        CHECK(api.decoder_push(decoder, &input, &consumed) == OOA_OK && consumed == sizeof(data));
        CHECK(api.decoder_finish(decoder) == OOA_OK);
        ooa_frame* frame = NULL;
        CHECK(api.decoder_receive(decoder, &frame) == OOA_CONFIG_CHANGED && !frame);

        const uint64_t selected_offset = source_offset + source * core_bytes;
        const uint32_t channels = source ? 5 : 1;
        ooa_stream_config pending = INIT(ooa_stream_config);
        CHECK(api.decoder_pending_config(decoder, &pending) == OOA_OK &&
              pending.presentation_source_id == source && pending.presentation_id == source + 1 &&
              pending.source_byte_offset == selected_offset && pending.speakers.count == channels &&
              pending.pts.valid && pending.pts.ticks == -431);
        CHECK(api.decoder_accept_config(decoder, pending.config_id, 0) == OOA_OK);
        CHECK(api.decoder_receive(decoder, &frame) == OOA_OK && frame);
        ooa_frame_info info = INIT(ooa_frame_info);
        CHECK(api.frame_info(frame, &info) == OOA_OK && info.presentation_source_id == source &&
              info.presentation_id == source + 1 && info.config_id == pending.config_id &&
              info.source_byte_offset == selected_offset && info.signal_count == channels &&
              info.sample_count == 1536 && info.source_pts.valid && info.source_pts.ticks == -431 &&
              info.dts.valid && info.dts.ticks == -509);

        int nonzero = 0;
        for (uint32_t ch = 0; ch < channels; ++ch) {
            ooa_signal_view signal = INIT(ooa_signal_view);
            CHECK(api.frame_signal(frame, ch, &signal) == OOA_OK && signal.samples &&
                  signal.sample_count == info.sample_count && signal.sample_stride == 1);
            for (uint32_t i = 0; i < signal.sample_count; ++i)
                nonzero |= signal.samples[i] != 0;
        }
        CHECK(nonzero);
        api.frame_release(frame);
        CHECK(api.decoder_receive(decoder, &frame) == OOA_END && !frame);
        api.decoder_destroy(decoder);
    }
}

#if OOA_ABI_MINOR >= 2
/* ABI 1.2: one unit of an AC-3 core (programme 0) and an E-AC-3 independent
   substream re-authored as programme 1, twice. Every prefix of the first unit
   needs more bytes, or is truncated at the end; the unit ends where the next
   unit's first syncframe header begins, or at the end of the bytes. */
static void test_access_unit_probe(const char* mono, const char* room) {
    enum { core_bytes = 128, room_bytes = 432, unit = core_bytes + room_bytes };
    unsigned char data[2 * unit];
    read_fixture(mono, data, core_bytes);
    read_fixture(room, data + core_bytes, room_bytes);
    data[core_bytes + 2] = (unsigned char)((data[core_bytes + 2] & ~0x38u) | 0x08u);
    update_eac3_crc(data + core_bytes, room_bytes);
    memcpy(data + unit, data, unit);

    ooa_probe_input in = INIT(ooa_probe_input);
    in.bytes = data;
    in.byte_count = sizeof(data);
    ooa_access_unit_info info = INIT(ooa_access_unit_info);
    CHECK(api.access_unit_probe(&in, &info) == OOA_OK && info.written_size == sizeof(info));
    CHECK(info.byte_count == unit && info.sample_rate == 48000 && info.sample_count == 1536 &&
          info.syncframe_count == 2 && info.time_groups == 1 && info.programme_count == 2 &&
          info.dependent_substreams == 0 && info.programmes[0].stream_type == OOA_PROGRAMME_AC3_CORE &&
          info.programmes[1].stream_type == OOA_PROGRAMME_INDEPENDENT && info.programmes[0].dependent_substreams == 0);
    for (uint64_t n = 0; n <= unit + 7; ++n) {
        for (uint32_t at_end = 0; at_end < 2; ++at_end) {
            in.byte_count = n;
            in.at_end = at_end;
            memset(&info, 0, sizeof(info));
            info.struct_size = sizeof(info);
            const ooa_status status = api.access_unit_probe(&in, &info);
            if (n == core_bytes && at_end) /* The stream may end after programme 0's syncframe. */
                CHECK(status == OOA_OK && info.byte_count == core_bytes && info.programme_count == 1);
            else if (n == unit && at_end)
                CHECK(status == OOA_OK && info.byte_count == unit);
            else if (n == unit + 7)
                CHECK(status == OOA_OK && info.byte_count == unit);
            else if (!at_end)
                CHECK(status == OOA_NEED_INPUT);
            else
                CHECK(status == OOA_TRUNCATED && info.error_byte_offset <= n);
        }
    }
    in.at_end = 0;
    in.byte_count = sizeof(data);
    /* The next unit starts where the first ended. */
    in.bytes = data + unit;
    in.byte_count = unit;
    in.at_end = 1;
    CHECK(api.access_unit_probe(&in, &info) == OOA_OK && info.byte_count == unit);
    /* Bytes that do not start at programme 0, or at a syncword, are not a unit. */
    in.bytes = data + core_bytes;
    in.byte_count = room_bytes;
    CHECK(api.access_unit_probe(&in, &info) == OOA_CORRUPT && info.error_byte_offset == 0);
    unsigned char bad[unit];
    memcpy(bad, data, unit);
    bad[0] ^= 0xff;
    in.bytes = bad;
    in.byte_count = unit;
    CHECK(api.access_unit_probe(&in, &info) == OOA_CORRUPT && info.error_byte_offset == 0);
    /* An older, shorter output structure keeps its complete prefix. */
    in.bytes = data;
    ooa_access_unit_info older;
    memset(&older, 0xab, sizeof(older));
    older.struct_size = offsetof(ooa_access_unit_info, programmes);
    CHECK(api.access_unit_probe(&in, &older) == OOA_OK && older.byte_count == unit &&
          older.written_size == offsetof(ooa_access_unit_info, programmes) && older.required_size == sizeof(older) &&
          ((unsigned char*)&older)[offsetof(ooa_access_unit_info, programmes)] == 0xab);
    in.required_flags = 1;
    CHECK(api.access_unit_probe(&in, &info) == OOA_UNSUPPORTED);
    in.required_flags = 0;
    in.bytes = NULL;
    CHECK(api.access_unit_probe(&in, &info) == OOA_INVALID_ARGUMENT);
    CHECK(api.access_unit_probe(NULL, &info) == OOA_INVALID_ARGUMENT);
}
#endif

static void layout_case(uint32_t preset, uint32_t channels) {
    ooa_render_config cfg = INIT(ooa_render_config);
    cfg.sample_rate = 48000;
    cfg.layout = preset;
    cfg.epoch = 8;
    ooa_renderer* r = NULL;
    CHECK(api.renderer_create(&cfg, &r) == OOA_OK);
    ooa_speaker speakers[16];
    ooa_plane_desc planes[16];
    uint64_t ids[16];
    float samples[16][2];
    for (uint32_t i = 0; i < channels; i++) {
        ooa_speaker_view view = INIT(ooa_speaker_view);
        CHECK(api.renderer_speaker(r, i, &view) == OOA_OK);
        speakers[i] = view.speaker;
        ids[i] = 101 + i;
        samples[i][0] = i + 1;
        samples[i][1] = -samples[i][0];
        planes[i] = (ooa_plane_desc){sizeof(planes[i]), ids[i], samples[i], 1};
    }
    ooa_element_desc bed = INIT(ooa_element_desc);
    bed.kind = OOA_DIRECT_SPEAKERS;
    bed.element_id = 73;
    bed.signal_ids = ids;
    bed.signal_count = channels;
    bed.speakers = (ooa_array){speakers, channels, sizeof(*speakers)};
    ooa_frame_desc desc = INIT(ooa_frame_desc);
    desc.epoch = 8;
    desc.sample_rate = 48000;
    desc.start_sample = -1;
    desc.sample_count = 2;
    desc.planes = (ooa_array){planes, channels, sizeof(*planes)};
    desc.elements = (ooa_array){&bed, 1, sizeof(bed)};
    desc.codec_valid = (ooa_range){1, 1, 1, 2};
    ooa_frame* frame = NULL;
    CHECK(api.frame_create(&desc, &frame) == OOA_OK);
    memset(samples, 0, sizeof(samples));
    memset(ids, 0, sizeof(ids));
    ooa_element_view view = INIT(ooa_element_view);
    CHECK(api.frame_element(frame, 0, &view) == OOA_OK && view.signal_count == channels &&
          view.signal_ids[0] == 101);
    float storage[16][4], *outputs[16];
    uint32_t strides[16];
    for (uint32_t i = 0; i < channels; i++) {
        outputs[i] = storage[i];
        strides[i] = 2;
        for (int k = 0; k < 4; k++)
            storage[i][k] = 438;
    }
    ooa_audio_buffer b = {sizeof(b), channels, 1, outputs, strides};
    ooa_render_result result = INIT(ooa_render_result);
    CHECK(api.renderer_process(r, frame, &b, &result) == OOA_BUFFER_TOO_SMALL);
    CHECK(result.required_frames == 2 && !result.committed_frames);
    for (uint32_t i = 0; i < channels; i++)
        for (int k = 0; k < 4; k++)
            CHECK(storage[i][k] == 438);
    b.frame_capacity = 2;
    CHECK(api.renderer_process(r, frame, &b, &result) == OOA_OK && result.committed_frames == 2);
    CHECK(result.codec_valid.begin_known && result.codec_valid.begin == 1 && result.start_sample == -1);
    for (uint32_t i = 0; i < channels; i++) {
        CHECK(storage[i][0] == i + 1 && storage[i][2] == -(float)(i + 1));
        CHECK(storage[i][1] == 438 && storage[i][3] == 438);
    }
    CHECK(api.renderer_process(r, frame, &b, &result) == OOA_INVALID_STATE && result.output_frames == 0);
    CHECK(api.renderer_drain(r, &result) == OOA_END);
    CHECK(api.renderer_reset(r, 8) == OOA_OK);
    CHECK(api.renderer_process(r, frame, &b, &result) == OOA_OK);
    api.renderer_destroy(r);
    api.frame_release(frame);
}

/* OOA_9_1_6 under every native profile: sixteen named outputs at the S448
   Table A.9 positions, appended after the existing layout values. */
static void test_native_9_1_6(void) {
    static const struct {
        uint32_t role;
        double azimuth, elevation;
    } speakers[] = {
        {OOA_FRONT_LEFT, 30, 0},       {OOA_FRONT_RIGHT, -30, 0},      {OOA_CENTRE, 0, 0},
        {OOA_LFE, 0, 0},               {OOA_SIDE_LEFT, 90, 0},         {OOA_SIDE_RIGHT, -90, 0},
        {OOA_REAR_LEFT, 135, 0},       {OOA_REAR_RIGHT, -135, 0},      {OOA_WIDE_LEFT, 60, 0},
        {OOA_WIDE_RIGHT, -60, 0},      {OOA_TOP_FRONT_LEFT, 30, 30},   {OOA_TOP_FRONT_RIGHT, -30, 30},
        {OOA_TOP_SIDE_LEFT, 90, 30},   {OOA_TOP_SIDE_RIGHT, -90, 30},  {OOA_TOP_REAR_LEFT, 135, 30},
        {OOA_TOP_REAR_RIGHT, -135, 30},
    };
    CHECK(OOA_9_1_6 == 9 && OOA_7_1_4 == 8);
    ooa_render_config cfg = INIT(ooa_render_config);
    cfg.layout = OOA_9_1_6;
    cfg.sample_rate = 48000;
    cfg.profile = OOA_OAMD_PROFILE;
    cfg.native_profile_known = 1;
    const uint32_t ids[] = {OOA_NATIVE_RENDER_S420_S448_V2, OOA_NATIVE_RENDER_OOA_ROOM_V1,
                            OOA_NATIVE_RENDER_OOA_ISF_REFERENCE_V1, ISF_916_APPROX, ISF_OVERLAP};
    for (size_t p = 0; p < sizeof(ids) / sizeof(ids[0]); ++p) {
        if (ids[p] == ISF_OVERLAP && api.abi_minor < 93) continue;
        cfg.native_profile = ids[p];
        ooa_renderer* renderer = (void*)1;
        if (!supports(OOA_CAP_OAMD_RENDER)) {
            CHECK(api.renderer_create(&cfg, &renderer) == OOA_UNSUPPORTED && !renderer);
            continue;
        }
        CHECK(api.renderer_create(&cfg, &renderer) == OOA_OK && renderer);
        for (uint32_t ch = 0; ch < 16; ++ch) {
            ooa_speaker_view view = INIT(ooa_speaker_view);
            CHECK(api.renderer_speaker(renderer, ch, &view) == OOA_OK);
            CHECK(view.speaker.role == speakers[ch].role && view.speaker.custom_id == 0);
            CHECK(view.speaker.position_known == (view.speaker.role != OOA_LFE));
            if (view.speaker.position_known)
                CHECK(view.speaker.azimuth == speakers[ch].azimuth &&
                      view.speaker.elevation == speakers[ch].elevation && view.speaker.distance == 1);
        }
        ooa_speaker_view end = INIT(ooa_speaker_view);
        CHECK(api.renderer_speaker(renderer, 16, &end) == OOA_INVALID_ARGUMENT);
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_drain(renderer, &result) == OOA_END && result.native_profile_known &&
              result.native_profile == ids[p]);
        api.renderer_destroy(renderer);
    }
}

static void test_motion(void) {
    const uint64_t id = 918;
    float pcm[4] = {1, -1, 1, 1};
    ooa_plane_desc p = {sizeof(p), id, pcm, 1};
    ooa_motion motion = INIT(ooa_motion);
    motion.kind = OOA_ADM_POLAR;
    motion.begin_sample = 0;
    motion.end_sample = 1;
    motion.first = (ooa_endpoint){{30, 0, 1}, 1};
    motion.last = (ooa_endpoint){{-30, 0, 1}, 1};
    ooa_motion motions[2] = {motion, INIT(ooa_motion)};
    motions[1].kind = OOA_PHYSICAL_LINEAR;
    motions[1].begin_sample = 2;
    motions[1].end_sample = 3;
    motions[1].first = (ooa_endpoint){{0.5, 0.8660254037844386, 0}, 1};
    motions[1].last = (ooa_endpoint){{-0.5, 0.8660254037844386, 0}, 0.5};
    ooa_element_desc obj = INIT(ooa_element_desc);
    obj.kind = OOA_OBJECT;
    obj.element_id = 3;
    obj.signal_ids = &id;
    obj.signal_count = 1;
    obj.motions = ARRAY(motions);
    ooa_frame_desc desc = INIT(ooa_frame_desc);
    desc.sample_rate = 48000;
    desc.sample_count = 4;
    desc.planes = (ooa_array){&p, 1, sizeof(p)};
    desc.elements = (ooa_array){&obj, 1, sizeof(obj)};
    ooa_frame* f = (void*)1;
    desc.required_flags = 3;
    CHECK(api.frame_create(&desc, &f) == OOA_UNSUPPORTED && !f);
    desc.required_flags = 0;
    CHECK(api.frame_create(&desc, &f) == OOA_OK);
    ooa_update_view u = INIT(ooa_update_view);
    CHECK(api.frame_update(f, 0, &u) == OOA_OK && u.element_id == 3 && u.activation == OOA_INITIAL &&
          u.first.position.x == 30);
    CHECK(api.frame_update(f, 1, &u) == OOA_OK && u.kind == OOA_PHYSICAL_LINEAR && u.activation == OOA_UPDATE &&
          u.begin_sample == 2 && u.end_sample == 3 && u.first.position.x == 0.5 && u.last.gain == 0.5);
    if (supports(OOA_CAP_SCENE_RENDER)) {
        ooa_render_config cfg = INIT(ooa_render_config);
        cfg.layout = OOA_STEREO;
        cfg.sample_rate = 48000;
        ooa_renderer* r = NULL;
        CHECK(api.renderer_create(&cfg, &r) == OOA_OK);
        float l[4], rr[4];
        float* planes[] = {l, rr};
        ooa_audio_buffer b = {sizeof(b), 2, 4, planes, NULL};
        ooa_render_result result = INIT(ooa_render_result);
        CHECK(api.renderer_process(r, f, &b, &result) == OOA_OK && l[0] > .99f && rr[1] < -.99f);
        CHECK(rr[2] > .99f && l[2] < .001f && l[3] > .499f && l[3] < .501f && rr[3] < .001f);
        CHECK(api.renderer_reset(r, 0) == OOA_OK);
        ooa_frame* bad = NULL;
        motions[0].first.gain = motions[0].last.gain = FLT_MAX;
        pcm[0] = FLT_MAX;
        CHECK(api.frame_create(&desc, &bad) == OOA_OK);
        CHECK(api.renderer_process(r, bad, &b, &result) == OOA_DEPENDENCY_ERROR && !result.output_frames);
        CHECK(api.renderer_process(r, f, &b, &result) == OOA_INVALID_STATE);
        ooa_diagnostic diag = INIT(ooa_diagnostic);
        CHECK(api.renderer_diagnostic(r, &diag) == OOA_OK && diag.status == OOA_DEPENDENCY_ERROR);
        CHECK(api.renderer_reset(r, 0) == OOA_OK && api.renderer_process(r, f, &b, &result) == OOA_OK);
        api.frame_release(bad);
        api.renderer_destroy(r);
        if (supports(OOA_CAP_OAMD_RENDER)) {
            cfg.layout = OOA_7_1_4;
            CHECK(api.renderer_create(&cfg, &r) == OOA_OK);
            float storage[12][4], *outputs[12];
            for (uint32_t i = 0; i < 12; ++i)
                outputs[i] = storage[i];
            b.channel_count = 12;
            b.planes = outputs;
            /* Endpoints at +-30 degrees play on the front pair alone, as in stereo. */
            CHECK(api.renderer_process(r, f, &b, &result) == OOA_OK && result.output_frames == 4);
            for (uint32_t i = 0; i < 12; ++i)
                for (uint32_t n = 0; n < 4; ++n)
                    CHECK(fabsf(storage[i][n] - (i == 0 ? l[n] : i == 1 ? rr[n] : 0)) <= 1e-6f);
            api.renderer_destroy(r);
        }
    }
    api.frame_release(f);
}

int main(int argc, char** argv) {
    CHECK(argc == 3 && ooa_get_api(OOA_ABI_MAJOR, OOA_ABI_MINOR, sizeof(api), &api) == OOA_OK);
    test_prefix();
#if OOA_ABI_MINOR >= 3
    test_iamf_capabilities();
#endif
    test_native_profiles();
    test_native_9_1_6();
    test_native_isf_pcm(argv[2]);
    test_decoder(argv[1]);
    test_programme_selection(argv[1], argv[2]);
#if OOA_ABI_MINOR >= 2
    test_access_unit_probe(argv[1], argv[2]);
#endif
    test_motion();
    if (supports(OOA_CAP_SCENE_RENDER)) {
        layout_case(OOA_STEREO, 2);
        layout_case(OOA_5_1, 6);
        layout_case(OOA_5_1_2_TOP_SIDE, 8);
        layout_case(OOA_7_1_2_TOP_SIDE, 10);
        if (supports(OOA_CAP_OAMD_RENDER)) {
            layout_case(OOA_7_1_4, 12);
            if (api.abi_minor >= 92) {
                layout_case(LAYOUT_716, 14);
                layout_case(LAYOUT_914, 14);
            }
            layout_case(OOA_9_1_6, 16);
        }
    }
    api.frame_release(NULL);
    api.frame_retain(NULL);
    api.decoder_destroy(NULL);
    api.renderer_destroy(NULL);
    return 0;
}
