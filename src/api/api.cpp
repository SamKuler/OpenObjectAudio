// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"

#ifdef OOA_HAVE_OAMD_RENDERER
#include <ooa/oamd_renderer.hpp>
#endif

namespace host {
ooa_status OOA_CALL query_capability(const ooa_capability_query* query, ooa_capability_info* out) noexcept {
    ooa_capability_query q{};
    auto status = input(query, q, OOA_END_FIELD(ooa_capability_query, feature));
    if (status != OOA_OK)
        return status;
    if (q.required_flags)
        return OOA_UNSUPPORTED;
    status = validate_native_selection(q, q.feature == OOA_CAP_OAMD_RENDER);
    if (status != OOA_OK)
        return status;
    ooa_capability_info result{};
    result.library_version = OOA_VERSION_STRING;
    switch (q.feature) {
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
        result.supported = 1;
#endif
        break;
    case OOA_CAP_IAMF_DECODE:
    case OOA_CAP_OAR_RENDER:
#ifdef OOA_HAVE_IAMF
        result.supported = 1;
#endif
        break;
    case OOA_CAP_OAMD_RENDER:
        if (q.native_profile_known) {
            result.native_render_profile_known = 1;
            result.native_render_profile = q.native_profile;
        }
#ifdef OOA_HAVE_OAMD_RENDERER
        else {
            result.native_render_profile_known = 1;
            result.native_render_profile = static_cast<uint32_t>(ooa::OamdRenderer::profile);
        }
        result.supported = ooa::OamdRenderer::supports_profile(
            static_cast<ooa::OamdRenderProfile>(result.native_render_profile));
#endif
        break;
    default:
        if (q.feature > OOA_CAP_ADM_READ)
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
                         iamf_mp4_locate};
    std::memcpy(out, &api, api.written_size);
    return OOA_OK;
}
