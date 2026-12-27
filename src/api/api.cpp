// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"

#if defined(OOA_HAVE_OAMD_RENDERER) || defined(OOA_HAVE_TRUEHD_RENDERER)
#include <ooa/oamd_renderer.hpp>
#endif

namespace host {
ooa_status OOA_CALL query_capability(const ooa_capability_query* query, ooa_capability_info* out) noexcept {
    ooa_capability_query q{};
    auto status = input(query, q, OOA_END_FIELD(ooa_capability_query, feature));
    if (status != OOA_OK)
        return status;
    constexpr uint32_t scene_flags = OOA_FRAME_GAIN_SMOOTHING | OOA_SCENE_CLONEABLE |
                                     OOA_FRAME_RESET_GAIN_HISTORY | OOA_LAYOUT_MIX_SMOOTHING |
                                     OOA_POINT_LAYOUT_MIXES;
    constexpr uint32_t render_flags = scene_flags | OOA_FRAME_OUTPUT_GAINS | OOA_FRAME_LAYOUT_MIXES;
    const auto presentation = q.required_flags & ~OOA_SCENE_CLONEABLE;
    const bool legacy = !presentation || presentation == OOA_DTS_MODE1_SCENE ||
                        presentation == OOA_DTS_HD_OBJECT_SCENE || presentation == OOA_DTS_HD_EXPANDED_SOURCES;
    const bool native_core = presentation == OOA_DTS_NATIVE_CORE || presentation == OOA_DTS_NATIVE_AUTO ||
                             q.required_flags == OOA_DTS_NATIVE_XCH;
    constexpr uint32_t ace_options = OOA_SCENE_CLONEABLE | OOA_DTS_UHD_REM | OOA_DTS_ACE_ENVELOPE_V1;
    const bool ace = (q.required_flags & ~ace_options) == OOA_DTS_NATIVE_ACE;
    const bool xll = presentation == OOA_DTS_NATIVE_XLL;
    const bool express = q.required_flags == OOA_DTS_NATIVE_EXPRESS ||
                         q.required_flags == OOA_DTS_SELECT_EXPRESS_PRESENTATION;
    const auto ear_rates = q.required_flags & ~(OOA_TRUEHD_CLONEABLE | OOA_TRUEHD_CLONE_HEAD_POSES);
    if (q.required_flags &&
        !(q.feature == OOA_CAP_JOC &&
          (q.required_flags == OOA_JOC_PHASE_RATES || q.required_flags == OOA_JOC_PHASE_HALF_RATES)) &&
        !(q.feature == OOA_CAP_IAMF_DECODE && q.required_flags == OOA_IAMF_HEADPHONE_LAYERS) &&
        !(q.feature == OOA_CAP_OAR_RENDER &&
          (q.required_flags == OOA_OAR_EXTENDED_TARGETS || q.required_flags == OOA_OAR_EXTERNAL_FILTERS)) &&
        !(q.feature == OOA_CAP_ADM_READ &&
          (q.required_flags == OOA_ADM_XML_GZIP || q.required_flags == OOA_ADM_OBJECT_CONTROLS)) &&
        !(q.feature == OOA_CAP_AC4_OAMD &&
          (q.required_flags == OOA_AC4_OAMD_WARP || q.required_flags == OOA_AC4_OAMD_TRIM ||
           q.required_flags == OOA_AC4_OAMD_LAYOUT_TRIM || q.required_flags == OOA_AC4_OAMD_SCREEN_TRIM ||
           q.required_flags == OOA_AC4_OAMD_BALANCE ||
           q.required_flags == (OOA_AC4_OAMD_LAYOUT_TRIM | OOA_AC4_BIND_ZONES))) &&
        !(q.feature == OOA_CAP_AC4_DIRECT_LFE && q.required_flags == OOA_AC4_DIRECT_DUAL_LFE) &&
        !((q.feature == OOA_CAP_AC4_DIRECT_SLOTS || q.feature == OOA_CAP_AC4_AJOC_SLOTS) &&
          q.required_flags == OOA_AC4_WIDE_OBJECTS) &&
        !((q.feature == OOA_CAP_MPEGH_FD_OBJECTS || q.feature == OOA_CAP_MPEGH_FD_HOA ||
           q.feature == OOA_CAP_MPEGH_FD_HOA_VARIABLE) &&
          q.required_flags == OOA_MPEGH_FD_METADATA_AT_END) &&
        !(q.feature == OOA_CAP_MPEGH_FD_OBJECTS &&
          (q.required_flags == OOA_MPEGH_FD_OAM_REUSE || q.required_flags == OOA_MPEGH_FD_OAM_PRIORITY ||
           q.required_flags == OOA_MPEGH_FD_OAM_GROUPS || q.required_flags == OOA_MPEGH_FD_OAM_PREROLL)) &&
        !(q.feature == OOA_CAP_MPEGH_FD_SPREAD &&
          (q.required_flags == OOA_MPEGH_FD_GROUP_SPREAD || q.required_flags == OOA_MPEGH_FD_OAM_PRIORITY ||
           q.required_flags == OOA_MPEGH_FD_FIXED_SPREAD_REFRESH)) &&
        !((q.feature == OOA_CAP_MPEGH_FD_BED || q.feature == OOA_CAP_MPEGH_FD_OBJECTS) &&
          q.required_flags == OOA_MPEGH_FD_BED_GROUPS) &&
        !(q.feature == OOA_CAP_MPEGH_FD_HOA &&
          (q.required_flags == OOA_MPEGH_FD_BED || q.required_flags == OOA_MPEGH_FD_OBJECTS ||
           q.required_flags == OOA_MPEGH_FD_MAE)) &&
        !(q.feature == OOA_CAP_MPEGH_FD_BED_DOWNMIX &&
          (q.required_flags == OOA_MPEGH_FD_DOWNMIX_EQ || q.required_flags == OOA_MPEGH_FD_ACTIVE_DOWNMIX ||
           q.required_flags == OOA_MPEGH_FD_GROUP_DOWNMIX || q.required_flags == OOA_MPEGH_FD_MAE)) &&
        !(q.feature == OOA_CAP_MPEGH_FD &&
          (q.required_flags == OOA_MPEGH_FD_EARCON || q.required_flags == OOA_MPEGH_FD_BASELINE)) &&
        !(q.feature == OOA_CAP_MPEGH_FD_BED && (q.required_flags == OOA_MPEGH_FD_BED_22_2 ||
                                               q.required_flags == OOA_MPEGH_FD_BED_22_2_INDEXED)) &&
        !(q.feature == OOA_CAP_SCENE_RENDER && (q.required_flags & ~(render_flags | OOA_SCENE_ADAPT_BED)) == 0) &&
        !(q.feature == OOA_CAP_SCENE_BINAURAL &&
          (q.required_flags & ~(render_flags | OOA_RENDER_CLONE_HEAD_POSES)) == 0) &&
        !(q.feature == OOA_CAP_DTS_DECODE &&
          (legacy || native_core || q.required_flags == OOA_DTS_NATIVE_VQ ||
           q.required_flags == OOA_DTS_NATIVE_XLL_CORE_DOUBLE_RATE ||
           q.required_flags == OOA_DTS_NATIVE_X96 || q.required_flags == OOA_DTS_NATIVE_HRA ||
           express || ace || xll)) &&
        !(q.feature == OOA_CAP_DTS_UHD_OBJECTS && dts_uhd_flags(q.required_flags & ~(scene_flags | OOA_DTS_UHD_HOA | OOA_DTS_UHD_REM))) &&
        !(q.feature == OOA_CAP_TRUEHD_DECODE &&
          (q.required_flags == OOA_TRUEHD_NATIVE_RATES || q.required_flags == OOA_TRUEHD_FOURTH_96K)) &&
        !(q.feature == OOA_CAP_TRUEHD_RENDER && truehd_speaker_rates(q.required_flags)) &&
        !(q.feature == OOA_CAP_TRUEHD_BINAURAL && (!ear_rates || truehd_binaural_rates(ear_rates))))
        return OOA_UNSUPPORTED;
    status = validate_native_selection(q, q.feature == OOA_CAP_OAMD_RENDER || q.feature == OOA_CAP_TRUEHD_RENDER);
    if (status != OOA_OK)
        return status;
    ooa_capability_info result{};
    result.library_version = OOA_VERSION_STRING;
    switch (q.feature) {
    case OOA_CAP_DTS_DECODE:
        if (xll) {
#ifdef OOA_HAVE_DTS_STREAMS
            result.supported = 1;
#endif
        } else if (ace) {
#ifdef OOA_HAVE_DTS_ACE
            result.supported = 1;
#endif
        } else if (native_core) {
#ifdef OOA_HAVE_DTS_CORE
            result.supported = 1;
#endif
        } else if (q.required_flags == OOA_DTS_NATIVE_VQ) {
#ifdef OOA_HAVE_DTS_VQ
            result.supported = 1;
#endif
        } else if (q.required_flags == OOA_DTS_NATIVE_XLL_CORE_DOUBLE_RATE) {
#ifdef OOA_HAVE_DTS_D9
            result.supported = 1;
#endif
        } else if (q.required_flags == OOA_DTS_NATIVE_X96) {
#ifdef OOA_HAVE_DTS_X96
            result.supported = 1;
#endif
        } else if (q.required_flags == OOA_DTS_NATIVE_HRA) {
#ifdef OOA_HAVE_DTS_HRA
            result.supported = 1;
#endif
        } else if (express) {
#ifdef OOA_HAVE_DTS_LBR
            result.supported = 1;
#endif
        } else {
#ifdef OOA_HAVE_DTS
            result.supported = 1;
#endif
        }
        break;
#ifdef OOA_HAVE_DTS_STREAMS
    case OOA_CAP_DTS_UHD_SYNC:
    case OOA_CAP_DTS_UHD_OBJECTS:
#endif
#ifdef OOA_HAVE_DTS
    case OOA_CAP_DTS_FIXED_HEIGHTS:
#endif
#ifdef OOA_HAVE_AC4_ASF
    case OOA_CAP_AC4_ASF:
    case OOA_CAP_AC4_ASF_MULTICHANNEL:
    case OOA_CAP_AC4_ASF_SEVEN_CHANNELS:
    case OOA_CAP_AC4_DIRECT_OBJECTS:
    case OOA_CAP_AC4_OAMD:
    case OOA_CAP_AC4_OAMD_PRECISION:
    case OOA_CAP_AC4_OAMD_ZONES:
    case OOA_CAP_AC4_OAMD_DIVERGENCE:
    case OOA_CAP_AC4_AJOC_CORE:
    case OOA_CAP_AC4_HFR:
    case OOA_CAP_AC4_PRESENTATION:
    case OOA_CAP_AC4_PLAYBACK:
    case OOA_CAP_AC4_GROUPED_CHANNELS:
    case OOA_CAP_AC4_EMBEDDED:
    case OOA_CAP_AC4_OAMD_WIDTH:
    case OOA_CAP_AC4_OAMD_ANCHORS:
    case OOA_CAP_AC4_DIRECT_LFE:
    case OOA_CAP_AC4_DIRECT_SUBSTREAMS:
    case OOA_CAP_AC4_DIRECT_SLOTS:
    case OOA_CAP_AC4_DISTRIBUTED_BEDS:
#endif
#ifdef OOA_HAVE_AC4_AJOC
    case OOA_CAP_AC4_AJOC_OBJECTS:
    case OOA_CAP_AC4_AJOC_WET:
    case OOA_CAP_AC4_AJOC_RATES:
    case OOA_CAP_AC4_AJOC_ADAPTIVE:
    case OOA_CAP_AC4_AJOC_ADAPTIVE_CORE:
    case OOA_CAP_AC4_AJOC_SLOTS:
    case OOA_CAP_AC4_DIRECT_QMF:
    case OOA_CAP_AC4_AJOC_GROUP_TIMING:
    case OOA_CAP_AC4_AJOC_SUBSTREAMS:
    case OOA_CAP_AC4_AJOC_MAIN:
    case OOA_CAP_AC4_MAIN_GROUPS:
#endif
#ifdef OOA_HAVE_MPEGH_FD
    case OOA_CAP_MPEGH_FD:
    case OOA_CAP_MPEGH_FD_DEPENDENT:
    case OOA_CAP_MPEGH_FD_SHORT:
    case OOA_CAP_MPEGH_FD_KBD:
    case OOA_CAP_MPEGH_FD_TNS:
    case OOA_CAP_MPEGH_FD_SEPARATE:
    case OOA_CAP_MPEGH_FD_BED:
    case OOA_CAP_MPEGH_FD_BED_DOWNMIX:
    case OOA_CAP_MPEGH_FD_OBJECTS:
    case OOA_CAP_MPEGH_FD_SPREAD:
    case OOA_CAP_MPEGH_FD_HOA:
    case OOA_CAP_MPEGH_FD_HOA_HIGHER:
    case OOA_CAP_MPEGH_FD_HOA_VARIABLE:
    case OOA_CAP_MPEGH_FD_HOA_VECTORS:
#ifdef OOA_HAVE_MPEGH_HOA_CODEBOOK
    case OOA_CAP_MPEGH_FD_HOA_CODEBOOK:
#endif
#ifdef OOA_HAVE_MPEGH_HOA_HUFFMAN
    case OOA_CAP_MPEGH_FD_HOA_HUFFMAN:
#endif
#ifdef OOA_HAVE_MPEGH_HOA_DIRECTIONS
    case OOA_CAP_MPEGH_FD_HOA_DIRECTIONS:
    case OOA_CAP_MPEGH_FD_HOA_SPATIAL_PREDICTION:
#endif
#ifdef OOA_HAVE_MPEGH_FDP
    case OOA_CAP_MPEGH_FD_FDP:
#endif
    case OOA_CAP_MPEGH_FD_PREDICTION:
    case OOA_CAP_MPEGH_FD_ELEMENT_LENGTHS:
    case OOA_CAP_MPEGH_FD_MAE:
    case OOA_CAP_MPEGH_FD_MAE_POSITION:
    case OOA_CAP_MPEGH_FD_MAE_DOWNMIX:
#endif
    case OOA_CAP_TRUEHD_SEGMENTS:
    case OOA_CAP_TRUEHD_DECODE:
#if defined(OOA_HAVE_TRUEHD_RENDERER) && defined(OOA_ISF_HEADER)
    case OOA_CAP_TRUEHD_ISF:
#endif
#if defined(OOA_HAVE_TRUEHD_RENDERER) && defined(OOA_HAVE_SCENE_BINAURAL)
    case OOA_CAP_TRUEHD_BINAURAL:
#endif
#ifdef OOA_HAVE_DECODER
    case OOA_CAP_DECODE:
#endif
#if defined(OOA_HAVE_DECODER) && defined(OOA_ETSI_HEADER)
    case OOA_CAP_JOC:
#endif
#ifdef OOA_HAVE_RENDERER
    case OOA_CAP_SCENE_RENDER:
#endif
#ifdef OOA_HAVE_OAMD_RENDERER
#ifdef OOA_ISF_HEADER
    case OOA_CAP_ISF:
#endif
#endif
        result.supported = 1;
        break;
    case OOA_CAP_ADM_READ:
#ifdef OOA_HAVE_ADM
#ifndef OOA_HAVE_ZLIB
        if (q.required_flags == OOA_ADM_XML_GZIP) break;
#endif
        result.supported = 1;
#endif
        break;
    case OOA_CAP_IAMF_DECODE:
    case OOA_CAP_OAR_RENDER:
#ifdef OOA_HAVE_IAMF
        result.supported = 1;
#endif
        break;
    case OOA_CAP_SCENE_BINAURAL:
#ifdef OOA_HAVE_SCENE_BINAURAL
        result.supported = 1;
#endif
        break;
    case OOA_CAP_OAMD_BINAURAL:
#if defined(OOA_HAVE_OAMD_RENDERER) && defined(OOA_HAVE_SCENE_BINAURAL)
        result.supported = 1;
#endif
        break;
    case OOA_CAP_OAMD_PREPARE:
#ifdef OOA_HAVE_OAMD_RENDERER
        result.supported = 1;
#endif
        break;
    case OOA_CAP_OAMD_RENDER:
    case OOA_CAP_TRUEHD_RENDER:
        if (q.native_profile_known) {
            result.native_render_profile_known = 1;
            result.native_render_profile = q.native_profile;
        }
#if defined(OOA_HAVE_OAMD_RENDERER) || defined(OOA_HAVE_TRUEHD_RENDERER)
#ifndef OOA_HAVE_OAMD_RENDERER
        if (q.feature == OOA_CAP_OAMD_RENDER) break;
#endif
        if (!q.native_profile_known) {
            result.native_render_profile_known = 1;
            result.native_render_profile = static_cast<uint32_t>(ooa::OamdRenderer::profile);
        }
        result.supported = ooa::OamdRenderer::supports_profile(
            static_cast<ooa::OamdRenderProfile>(result.native_render_profile));
#endif
        break;
    default:
        if (q.feature > OOA_CAP_AC4_MAIN_GROUPS)
            return OOA_UNSUPPORTED;
    }
    return output(out, result);
}
} // namespace host

extern "C" OOA_PUBLIC ooa_status OOA_CALL ooa_get_api(uint32_t major, uint32_t minor, uint32_t capacity,
                                                      void* out) {
    if (!out)
        return OOA_INVALID_ARGUMENT;
    if (major != OOA_ABI_MAJOR || minor > OOA_ABI_MINOR || capacity < OOA_END_FIELD(ooa_api_v1, abi_minor)) {
        std::memset(out, 0, capacity);
        return OOA_ABI_MISMATCH;
    }
    using namespace host;
    const ooa_api_v1 api{capacity,
                         prefix<ooa_api_v1>(capacity),
                         sizeof(ooa_api_v1),
                         OOA_ABI_MAJOR,
                         OOA_ABI_MINOR,
                         0,
                         query_capability,
                         decoder_create,
                         decoder_destroy,
                         decoder_push,
                         decoder_receive,
                         decoder_finish,
                         decoder_reset,
                         decoder_pending_config,
                         decoder_accept_config,
                         decoder_diagnostic,
                         frame_create,
                         frame_retain,
                         frame_release,
                         frame_info,
                         frame_signal,
                         frame_element,
                         frame_update,
                         frame_blob,
                         renderer_create,
                         renderer_destroy,
                         renderer_process,
                         renderer_drain,
                         renderer_reset,
                         renderer_diagnostic,
                         frame_source,
                         frame_issue,
                         frame_control,
                         frame_gain,
                         renderer_speaker,
                         access_unit_probe,
                         iamf_presentations,
                         iamf_reader_create,
                         iamf_reader_destroy,
                         iamf_reader_push,
                         iamf_reader_receive,
                         iamf_reader_finish,
                         iamf_reader_reset,
                         iamf_reader_diagnostic,
                         iamf_frame,
                         iamf_element,
                         iamf_parameter,
                         iamf_subblock,
                         oar_create,
                         oar_info,
                         oar_channel,
                         renderer_drain_audio,
                         adm_reader_open,
                         adm_reader_destroy,
                         adm_reader_read,
                         adm_reader_seek,
                         adm_reader_position,
                         adm_reader_metadata,
                         adm_metadata_release,
                         adm_metadata_info,
                         adm_programme,
                         adm_binding,
                         adm_binding_path,
                         adm_direct_speaker,
                         iamf_catalogue_create,
                         iamf_catalogue_release,
                         iamf_catalogue_info,
                         iamf_codec,
                         iamf_audio_element,
                         iamf_presentation,
                         iamf_sub_mix,
                         iamf_mix_element,
                         iamf_mix_layout,
                         iamf_mp4_open,
                         iamf_mp4_release,
                         iamf_mp4_info,
                         iamf_mp4_track,
                         iamf_mp4_sample,
                         iamf_mp4_edit,
                         iamf_mp4_locate,
                         adm_complementary_group,
                         binaural_filters,
                         renderer_set_binaural_filters,
                         renderer_add_head_pose,
                         render_plan_create,
                         render_plan_destroy,
                         renderer_prepare,
                         render_plan_execute,
                         truehd_create,
                         truehd_destroy,
                         truehd_push,
                         truehd_finish,
                         truehd_reset,
                         truehd_clone,
                         truehd_diagnostic,
                         dts_create,
                         dts_destroy,
                         dts_push,
                         dts_finish,
                         dts_reset,
                         dts_diagnostic,
                         dts_frame_info,
                         dts_clone,
                         renderer_clone,
                         dts_preroll,
                         dts_ace_frame_info,
                         adm_serial_create,
                         adm_serial_destroy,
                         adm_serial_push,
                         adm_serial_read,
                         adm_serial_remaining,
                         adm_serial_reset,
                         adm_serial_metadata,
                         adm_serial_change,
                         adm_serial_chunk_element,
                         adm_file_transports,
                         adm_reader_open_multi,
                         adm_serial_read_multi,
                         adm_matrix_term,
                         adm_matrix_block,
                         adm_matrix_bus,
                         adm_matrix_bus_term,
                         adm_matrix_bus_block,
                         adm_serial_write,
                         adm_serial_write_multi,
                         adm_serial_pull,
                         adm_serial_finish,
                         ac4_create,
                         ac4_destroy,
                         ac4_push,
                         ac4_finish,
                         ac4_reset,
                         ac4_diagnostic,
                         mpegh_create,
                         mpegh_destroy,
                         mpegh_push,
                         mpegh_finish,
                         mpegh_reset,
                         mpegh_diagnostic,
                         mpegh_interaction,
                         mpegh_select,
                         ac4_point_gains,
                         ac4_divergence_gains,
                         ac4_playback_create,
                         ac4_playback_destroy,
                         ac4_playback_push,
                         ac4_playback_finish,
                         ac4_playback_reset,
                         ac4_playback_diagnostic,
                         ac4_playback_select,
                         ac4_width_gains,
                         ac4_anchor_gains,
                         dts_uhd_find_sync,
                         dts_uhd_recover_sync,
                         truehd_feed_create,
                         truehd_feed_destroy,
                         truehd_feed_initialize,
                         truehd_feed_schedule,
                         truehd_feed_finish,
                         truehd_feed_next_request,
                         truehd_feed_deliver,
                         truehd_feed_fail,
                         truehd_feed_cancel,
                         truehd_feed_drop_from,
                         truehd_feed_next_unit,
                         truehd_feed_info,
                         truehd_add_head_pose,
                         ac4_slot_gains,
                         adm_serial_set_object_controls,
                         oar_set_speaker_target};
    std::memcpy(out, &api, api.written_size);
    return OOA_OK;
}
