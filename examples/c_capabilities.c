/* SPDX-License-Identifier: Apache-2.0 */
/* Prints the ABI of the ooa.h it was compiled with, the ABI and version of the
   library it loaded, and which modules that library was built with, as one
   line of JSON. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <ooa/ooa.h>
#include "loaded_library.h"

#include <stdio.h>

/* ooa_capability_query features in enum order (OOA_CAP_DECODE first). */
static const char* const feature_names[] = {
    "decode",        "joc",            "scene_render",  "oamd_render",
    "isf",           "realtime",       "iamf_decode",   "oar_render",
    "adm_read",      "scene_binaural", "oamd_binaural", "oamd_prepare",
    "truehd_decode", "truehd_render",  "truehd_isf",    "truehd_binaural",
    "dts_decode",    "dts_fixed_heights", "dts_uhd_objects", "ac4_asf",
    "ac4_asf_multichannel", "mpegh_fd", "ac4_asf_seven_channels",
    "mpegh_fd_dependent", "ac4_direct_objects", "ac4_oamd",
    "mpegh_fd_short", "ac4_ajoc_core", "ac4_ajoc_objects",
    "ac4_ajoc_wet", "mpegh_fd_kbd", "mpegh_fd_tns", "ac4_ajoc_rates", "mpegh_fd_separate", "mpegh_fd_bed",
    "mpegh_fd_objects", "ac4_ajoc_adaptive", "ac4_ajoc_adaptive_core", "mpegh_fd_spread", "ac4_direct_qmf",
    "mpegh_fd_hoa", "mpegh_fd_element_lengths", "mpegh_fd_mae",
    "mpegh_fd_mae_position", "mpegh_fd_mae_downmix", "ac4_oamd_precision", "ac4_oamd_zones",
    "mpegh_fd_hoa_higher", "ac4_oamd_divergence",
    "mpegh_fd_prediction", "ac4_ajoc_group_timing", "mpegh_fd_hoa_directions", "ac4_hfr", "ac4_presentation", "ac4_playback",
    "mpegh_fd_hoa_variable", "mpegh_fd_hoa_vectors", "ac4_grouped_channels", "ac4_embedded", "mpegh_fd_hoa_huffman",
    "ac4_oamd_width", "mpegh_fd_hoa_codebook",
    "ac4_oamd_anchors", "mpegh_fd_hoa_spatial_prediction", "dts_uhd_sync",
    "ac4_direct_lfe", "ac4_direct_substreams", "truehd_segments", "mpegh_fd_fdp", "mpegh_fd_bed_downmix",
    "ac4_ajoc_slots", "ac4_direct_slots",
    "ac4_distributed_beds", "ac4_ajoc_substreams", "ac4_ajoc_main", "ac4_main_groups"};
enum { FEATURE_COUNT = sizeof(feature_names) / sizeof(feature_names[0]) };

static void print_string(const char* text) {
    putchar('"');
    for (const unsigned char* c = (const unsigned char*)(text ? text : ""); *c; ++c) {
        if (*c == '"' || *c == '\\') {
            printf("\\%c", *c);
        } else if (*c < 0x20) {
            printf("\\u%04x", *c);
        } else {
            putchar(*c);
        }
    }
    putchar('"');
}

static _Bool supports(const ooa_api_v1* api, uint32_t feature, uint32_t flags) {
    const ooa_capability_query query = {.struct_size = sizeof(query), .feature = feature,
                                        .required_flags = flags};
    ooa_capability_info info = {.struct_size = sizeof(info)};
    return api->query_capability(&query, &info) == OOA_OK && info.supported;
}

#ifdef OOA_CLI_CAPABILITIES
int ooa_print_capabilities(int show_path) {
#else
int main(void) {
    const int show_path = 1;
#endif
    ooa_api_v1 api;
    /* Only the query entry of the ABI 1.1 prefix is needed. */
    ooa_status status = ooa_get_api(OOA_ABI_MAJOR, 1, sizeof(api), &api);
    if (status != OOA_OK || api.written_size < offsetof(ooa_api_v1, query_capability) + sizeof(api.query_capability)) {
        fprintf(stderr, "libooa does not provide the ABI %u.1 capability query (status %d)\n", OOA_ABI_MAJOR,
                (int)status);
        return 1;
    }
    _Bool supported[FEATURE_COUNT];
    const char* unrecognized[FEATURE_COUNT];
    int unrecognized_count = 0;
    const char* version = NULL;
    for (uint32_t feature = 0; feature < FEATURE_COUNT; ++feature) {
        const ooa_capability_query query = {.struct_size = sizeof(query), .feature = feature};
        ooa_capability_info info = {.struct_size = sizeof(info)};
        status = api.query_capability(&query, &info);
        if (status == OOA_UNSUPPORTED) { /* Feature added after the loaded library. */
            supported[feature] = 0;
            unrecognized[unrecognized_count++] = feature_names[feature];
            continue;
        }
        if (status != OOA_OK) {
            fprintf(stderr, "query_capability(%s) returned %d\n", feature_names[feature], (int)status);
            return 1;
        }
        supported[feature] = info.supported != 0;
        if (feature == 0) {
            version = info.library_version;
        }
    }
#ifdef OOA_CLI_CAPABILITIES
    printf("{\"type\":\"capabilities\",\"abi_major\":%u,\"abi_minor\":%u,\"library_version\":",
           api.abi_major, api.abi_minor);
#else
    printf("{\"header_abi\":[%u,%u],\"library_abi\":[%u,%u],\"library_version\":", OOA_ABI_MAJOR, OOA_ABI_MINOR,
           api.abi_major, api.abi_minor);
#endif
    print_string(version);
    if (show_path) {
        fputs(",\"library_path\":", stdout);
        print_string(ooa_loaded_library(&api));
    }
    const _Bool clone = api.abi_minor >= 10 &&
        api.written_size >= offsetof(ooa_api_v1, dts_clone) + sizeof(api.dts_clone) && api.dts_clone;
    printf(",\"dts_clone\":%s,\"dts_native_auto\":%s,\"dts_native_auto_clone\":%s",
           clone && supports(&api, OOA_CAP_DTS_DECODE, OOA_SCENE_CLONEABLE) ? "true" : "false",
           api.abi_minor >= 101 && supports(&api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_AUTO) ? "true" : "false",
           api.abi_minor >= 101 && clone && supports(&api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_AUTO | OOA_SCENE_CLONEABLE)
               ? "true" : "false");
    fputs(",\"joc_phase_rates\":[", stdout);
    if (supported[OOA_CAP_JOC]) {
        if (api.abi_minor >= 125 && supports(&api, OOA_CAP_JOC, OOA_JOC_PHASE_HALF_RATES))
            fputs("16000,22050,24000,", stdout);
        if (api.abi_minor >= 116 && supports(&api, OOA_CAP_JOC, OOA_JOC_PHASE_RATES)) fputs("32000,44100,", stdout);
        fputs("48000", stdout);
    }
    fputs("],\"truehd_fourth_rates\":[", stdout);
    if (supported[OOA_CAP_TRUEHD_DECODE]) {
        fputs("48000", stdout);
        if (supports(&api, OOA_CAP_TRUEHD_DECODE, OOA_TRUEHD_FOURTH_96K)) fputs(",96000", stdout);
    }
    fputs("],\"truehd_speaker_rates\":[", stdout);
    if (supported[OOA_CAP_TRUEHD_RENDER]) {
        fputs("48000", stdout);
        if (supports(&api, OOA_CAP_TRUEHD_RENDER, OOA_TRUEHD_RENDER_96K)) fputs(",96000", stdout);
    }
    fputs("],\"truehd_binaural_input_rates\":[", stdout);
    if (supported[OOA_CAP_TRUEHD_BINAURAL]) {
        fputs("48000", stdout);
        if (supports(&api, OOA_CAP_TRUEHD_BINAURAL, OOA_TRUEHD_BINAURAL_96K)) fputs(",96000", stdout);
    }
    fputc(']', stdout);
    const _Bool truehd_external = api.abi_minor >= 134 &&
        supports(&api, OOA_CAP_TRUEHD_BINAURAL, OOA_TRUEHD_EXTERNAL_FILTERS);
    printf(",\"truehd_external_filters\":%s", truehd_external ? "true" : "false");
#ifdef OOA_CLI_CAPABILITIES
#ifdef OOA_CLI_MYSOFA
    printf(",\"cli_truehd_sofa\":%s", truehd_external ? "true" : "false");
#else
    fputs(",\"cli_truehd_sofa\":false", stdout);
#endif
#endif
    const _Bool reuse_oam = api.abi_minor >= 112 &&
        supports(&api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_REUSE);
    printf(",\"mpegh_fd_oam_reuse\":%s", reuse_oam ? "true" : "false");
    printf(",\"adm_object_controls\":%s", api.abi_minor >= 117 &&
        supports(&api, OOA_CAP_ADM_READ, OOA_ADM_OBJECT_CONTROLS) ? "true" : "false");
    printf(",\"iamf_headphone_layers\":%s", api.abi_minor >= 130 &&
        supports(&api, OOA_CAP_IAMF_DECODE, OOA_IAMF_HEADPHONE_LAYERS) ? "true" : "false");
    printf(",\"oar_external_filters\":%s", api.abi_minor >= 131 &&
        supports(&api, OOA_CAP_OAR_RENDER, OOA_OAR_EXTERNAL_FILTERS) ? "true" : "false");
    printf(",\"oar_extended_targets\":%s", api.abi_minor >= 119 &&
        supports(&api, OOA_CAP_OAR_RENDER, OOA_OAR_EXTENDED_TARGETS) ? "true" : "false");
    printf(",\"mpegh_fd_downmix_eq\":%s", api.abi_minor >= 120 &&
        supports(&api, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_DOWNMIX_EQ) ? "true" : "false");
    printf(",\"mpegh_fd_active_downmix\":%s", api.abi_minor >= 124 &&
        supports(&api, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_ACTIVE_DOWNMIX) ? "true" : "false");
    printf(",\"dts_express_lfe_bits\":%s", api.abi_minor >= 128 &&
        supports(&api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_EXPRESS) ? "true" : "false");
    printf(",\"mpegh_fd_mae_hoa\":%s", api.abi_minor >= 133 &&
        supports(&api, OOA_CAP_MPEGH_FD_HOA, OOA_MPEGH_FD_MAE) ? "true" : "false");
    printf(",\"mpegh_fd_object_hoa\":%s", api.abi_minor >= 132 &&
        supports(&api, OOA_CAP_MPEGH_FD_HOA, OOA_MPEGH_FD_OBJECTS) ? "true" : "false");
    printf(",\"mpegh_fd_bed_hoa\":%s", api.abi_minor >= 131 &&
        supports(&api, OOA_CAP_MPEGH_FD_HOA, OOA_MPEGH_FD_BED) ? "true" : "false");
    printf(",\"mpegh_fd_bed_groups\":%s", api.abi_minor >= 129 &&
        supports(&api, OOA_CAP_MPEGH_FD_BED, OOA_MPEGH_FD_BED_GROUPS) ? "true" : "false");
    printf(",\"mpegh_fd_object_bed_groups\":%s", api.abi_minor >= 129 &&
        supports(&api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_BED_GROUPS) ? "true" : "false");
    printf(",\"mpegh_fd_mae_downmix_matrix\":%s", api.abi_minor >= 130 &&
        supports(&api, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_MAE) ? "true" : "false");
    printf(",\"mpegh_fd_group_downmix\":%s", api.abi_minor >= 127 &&
        supports(&api, OOA_CAP_MPEGH_FD_BED_DOWNMIX, OOA_MPEGH_FD_GROUP_DOWNMIX) ? "true" : "false");
    printf(",\"mpegh_fd_baseline\":%s", api.abi_minor >= 126 &&
        supports(&api, OOA_CAP_MPEGH_FD, OOA_MPEGH_FD_BASELINE) ? "true" : "false");
    printf(",\"mpegh_fd_oam_preroll\":%s", api.abi_minor >= 125 &&
        supports(&api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_PREROLL) ? "true" : "false");
    printf(",\"ac4_oamd_layout_trim\":%s", api.abi_minor >= 125 &&
        supports(&api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_LAYOUT_TRIM) ? "true" : "false");
    printf(",\"ac4_oamd_balance\":%s", api.abi_minor >= 130 &&
        supports(&api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_BALANCE) ? "true" : "false");
    printf(",\"ac4_oamd_screen_trim\":%s", api.abi_minor >= 129 &&
        supports(&api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_SCREEN_TRIM) ? "true" : "false");
    printf(",\"ac4_oamd_snap_trim\":%s", api.abi_minor >= 127 &&
        supports(&api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_LAYOUT_TRIM | OOA_AC4_BIND_ZONES) ? "true" : "false");
    printf(",\"ac4_oamd_trim\":%s", api.abi_minor >= 124 &&
        supports(&api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_TRIM) ? "true" : "false");
    printf(",\"ac4_oamd_warp\":%s", api.abi_minor >= 123 &&
        supports(&api, OOA_CAP_AC4_OAMD, OOA_AC4_OAMD_WARP) ? "true" : "false");
    printf(",\"mpegh_fd_oam_at_end\":%s", api.abi_minor >= 123 &&
        supports(&api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_METADATA_AT_END) ? "true" : "false");
    printf(",\"mpegh_fd_hoa_variable_at_end\":%s", api.abi_minor >= 128 &&
        supports(&api, OOA_CAP_MPEGH_FD_HOA_VARIABLE, OOA_MPEGH_FD_METADATA_AT_END) ? "true" : "false");
    printf(",\"mpegh_fd_hoa_at_end\":%s", api.abi_minor >= 123 &&
        supports(&api, OOA_CAP_MPEGH_FD_HOA, OOA_MPEGH_FD_METADATA_AT_END) ? "true" : "false");
    printf(",\"mpegh_fd_fixed_spread_refresh\":%s", api.abi_minor >= 122 &&
        supports(&api, OOA_CAP_MPEGH_FD_SPREAD, OOA_MPEGH_FD_FIXED_SPREAD_REFRESH) ? "true" : "false");
    printf(",\"mpegh_fd_spread_priority\":%s", api.abi_minor >= 121 &&
        supports(&api, OOA_CAP_MPEGH_FD_SPREAD, OOA_MPEGH_FD_OAM_PRIORITY) ? "true" : "false");
    printf(",\"mpegh_fd_group_spread\":%s", api.abi_minor >= 118 &&
        supports(&api, OOA_CAP_MPEGH_FD_SPREAD, OOA_MPEGH_FD_GROUP_SPREAD) ? "true" : "false");
    printf(",\"mpegh_fd_oam_groups\":%s", api.abi_minor >= 117 &&
        supports(&api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_GROUPS) ? "true" : "false");
    const _Bool priority_oam = api.abi_minor >= 115 &&
        supports(&api, OOA_CAP_MPEGH_FD_OBJECTS, OOA_MPEGH_FD_OAM_PRIORITY);
    printf(",\"mpegh_fd_oam_priority\":%s", priority_oam ? "true" : "false");
    const _Bool bed_22_2 = api.abi_minor >= 111 &&
        supports(&api, OOA_CAP_MPEGH_FD_BED, OOA_MPEGH_FD_BED_22_2);
    printf(",\"mpegh_fd_bed_22_2\":%s", bed_22_2 ? "true" : "false");
    const _Bool indexed_22_2 = api.abi_minor >= 113 &&
        supports(&api, OOA_CAP_MPEGH_FD_BED, OOA_MPEGH_FD_BED_22_2_INDEXED);
    printf(",\"mpegh_fd_bed_22_2_indexed\":%s", indexed_22_2 ? "true" : "false");
    const _Bool earcon = api.abi_minor >= 113 &&
        supports(&api, OOA_CAP_MPEGH_FD, OOA_MPEGH_FD_EARCON);
    printf(",\"mpegh_fd_earcon\":%s", earcon ? "true" : "false");
    const _Bool motion = api.abi_minor >= 106 &&
        api.written_size >= offsetof(ooa_api_v1, truehd_add_head_pose) + sizeof(api.truehd_add_head_pose) &&
        api.truehd_add_head_pose && supports(&api, OOA_CAP_TRUEHD_BINAURAL, OOA_TRUEHD_CLONE_HEAD_POSES);
    printf(",\"truehd_binaural_head_poses\":%s", motion ? "true" : "false");
    printf(",\"frame_render_query\":%s", api.abi_minor >= 135 &&
        api.written_size >= offsetof(ooa_api_v1, query_frame_render) + sizeof(api.query_frame_render) &&
        api.query_frame_render ? "true" : "false");
    printf(",\"scene_custom_array\":%s", api.abi_minor >= 135 &&
        supports(&api, OOA_CAP_SCENE_RENDER, OOA_SCENE_ADAPT_BED) ? "true" : "false");
    printf(",\"ac4_main_dual_lfe\":%s", api.abi_minor >= 135 &&
        supports(&api, OOA_CAP_AC4_AJOC_MAIN, OOA_AC4_DIRECT_DUAL_LFE) ? "true" : "false");
    const _Bool dual_lfe = api.abi_minor >= 115 &&
        supports(&api, OOA_CAP_AC4_DIRECT_LFE, OOA_AC4_DIRECT_DUAL_LFE);
    printf(",\"ac4_direct_dual_lfe\":%s", dual_lfe ? "true" : "false");
    printf(",\"ac4_direct_wide_objects\":%s", api.abi_minor >= 119 &&
        supports(&api, OOA_CAP_AC4_DIRECT_SLOTS, OOA_AC4_WIDE_OBJECTS) ? "true" : "false");
    printf(",\"ac4_ajoc_wide_objects\":%s", api.abi_minor >= 119 &&
        supports(&api, OOA_CAP_AC4_AJOC_SLOTS, OOA_AC4_WIDE_OBJECTS) ? "true" : "false");
    fputs(",\"ac4_direct_object_substreams\":", stdout);
    print_string(!supported[OOA_CAP_AC4_DIRECT_OBJECTS] ? "unavailable"
                 : supported[OOA_CAP_AC4_DIRECT_SUBSTREAMS] ? "multiple" : "single");
    fputs(",\"unrecognized_features\":[", stdout);
    for (int i = 0; i < unrecognized_count; ++i)
        printf("%s\"%s\"", i ? "," : "", unrecognized[i]);
    fputs("],\"features\":{", stdout);
    for (int feature = 0; feature < FEATURE_COUNT; ++feature) {
        printf("%s\"%s\":%s", feature ? "," : "", feature_names[feature], supported[feature] ? "true" : "false");
    }
    puts("}}");
    return 0;
}
