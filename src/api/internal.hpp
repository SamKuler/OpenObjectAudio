// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "layout.hpp"
#include <ooa/scene_frame.hpp>
#include <ooa/joc_scene_binding.hpp>
#include <atomic>
#ifdef OOA_HAVE_IAMF
#include <ooa/oar_renderer.hpp>
#endif

struct HostElement {
    ooa_element_view view{};
    std::vector<uint64_t> signals;
    std::vector<ooa_speaker> speakers;
    std::vector<const char*> adm_labels;
    // IAMF gain tracks; each points at its own subblocks.
    std::vector<ooa_iamf_gain_track> gain_tracks;
    std::vector<std::vector<ooa_iamf_gain_subblock>> gain_subblocks;
    std::vector<ooa_hoa_component> hoa_components; // An HOA element's, one per signal.
};
struct HostUpdate {
    ooa_update_view view{};
    ooa_oamd_state native{}, effective{};
    // ADM_POLAR processing parameters; frame_update points the view at them.
    std::optional<ooa_adm_object_params> first_params, last_params;
    std::vector<ooa_adm_zone> first_zones, last_zones;
    // Reference screens of screen-related endpoints, at stable addresses.
    std::shared_ptr<const ooa_adm_screen> first_screen, last_screen;
    std::optional<ooa_iamf_position> iamf_position; // IAMF_MOTION; frame_update points the view at it.
};
struct HostControl {
    ooa_control_view view{};
    std::vector<ooa_trim_config> trims;
    std::vector<uint8_t> disable;
};
struct HostSource {
    std::shared_ptr<const ooa::OamdFrame> native;
    const ooa::JocBindingMetadata* binding{};
    ooa::JocBindingOrigin origin;
    std::optional<int64_t> applies_at, coverage_end;
};
struct ooa_frame {
#ifdef OOA_HAVE_IAMF
    std::optional<ooa::IamfFrame> iamf;
    std::shared_ptr<const std::vector<ooa::IamfElementInfo>> iamf_elements;
#endif
    mutable std::atomic<size_t> refs{1};
    ooa_frame_info info{};
    std::shared_ptr<const ooa::SceneFrame> scene;
    std::shared_ptr<const ooa::JocBoundFrame> bound;
    std::vector<ooa_signal_view> signals;
    std::vector<HostElement> elements;
    std::vector<HostUpdate> updates;
    std::vector<ooa_blob_view> blobs;
    std::vector<HostSource> sources;
    std::vector<HostControl> controls;
    std::vector<ooa_gain_view> gains;
};

namespace host {
template <class T> ooa_array array(const std::vector<T>& v) {
    return {v.data(), static_cast<uint32_t>(v.size()), sizeof(T)};
}
template <class T, class F> ooa_status each(ooa_array a, uint32_t minimum, F consume) {
    if (a.count &&
        (!a.data || a.stride < minimum || a.count > std::numeric_limits<ptrdiff_t>::max() / a.stride))
        return OOA_INVALID_ARGUMENT;
    auto base = static_cast<const unsigned char*>(a.data);
    for (uint32_t i = 0; i < a.count; ++i) {
        auto ptr = base + size_t(i) * a.stride;
        uint32_t sz;
        std::memcpy(&sz, ptr, sizeof(sz));
        if (sz > a.stride)
            return OOA_INVALID_ARGUMENT;
        T value{};
        auto st = input(reinterpret_cast<const T*>(ptr), value, minimum);
        if (st != OOA_OK || (st = consume(value)) != OOA_OK)
            return st;
    }
    return OOA_OK;
}
ooa_speaker speaker(const ooa::Speaker& s);
ooa_status speakers(ooa_array input, ooa::SpeakerLayout& result);
void build_views(ooa_frame&);
ooa_slot slot_identity(const ooa::OamdSlot&);
void inspect_source(ooa_frame&, const std::shared_ptr<const ooa::OamdFrame>&, const ooa::JocBindingOrigin&);
void fill_info(ooa_frame_info&, const ooa::FrameInfo&);
ooa_status OOA_CALL query_capability(const ooa_capability_query*, ooa_capability_info*) noexcept;
ooa_status OOA_CALL decoder_create(const ooa_decoder_config*, ooa_decoder**) noexcept;
void OOA_CALL decoder_destroy(ooa_decoder*) noexcept;
ooa_status OOA_CALL decoder_push(ooa_decoder*, const ooa_input*, uint64_t*) noexcept;
ooa_status OOA_CALL decoder_receive(ooa_decoder*, ooa_frame**) noexcept;
ooa_status OOA_CALL decoder_finish(ooa_decoder*) noexcept;
ooa_status OOA_CALL decoder_reset(ooa_decoder*, uint64_t) noexcept;
ooa_status OOA_CALL decoder_pending_config(const ooa_decoder*, ooa_stream_config*) noexcept;
ooa_status OOA_CALL decoder_accept_config(ooa_decoder*, uint64_t, uint64_t) noexcept;
ooa_status OOA_CALL decoder_diagnostic(const ooa_decoder*, ooa_diagnostic*) noexcept;
ooa_status OOA_CALL frame_create(const ooa_frame_desc*, ooa_frame**) noexcept;
void OOA_CALL frame_retain(const ooa_frame*) noexcept;
void OOA_CALL frame_release(const ooa_frame*) noexcept;
ooa_status OOA_CALL frame_info(const ooa_frame*, ooa_frame_info*) noexcept;
ooa_status OOA_CALL frame_signal(const ooa_frame*, uint32_t, ooa_signal_view*) noexcept;
ooa_status OOA_CALL frame_element(const ooa_frame*, uint32_t, ooa_element_view*) noexcept;
ooa_status OOA_CALL frame_update(const ooa_frame*, uint32_t, ooa_update_view*) noexcept;
ooa_status OOA_CALL frame_blob(const ooa_frame*, uint32_t, ooa_blob_view*) noexcept;
ooa_status OOA_CALL renderer_create(const ooa_render_config*, ooa_renderer**) noexcept;
void OOA_CALL renderer_destroy(ooa_renderer*) noexcept;
ooa_status OOA_CALL renderer_process(ooa_renderer*, const ooa_frame*, const ooa_audio_buffer*,
                                     ooa_render_result*) noexcept;
ooa_status OOA_CALL renderer_drain(ooa_renderer*, ooa_render_result*) noexcept;
ooa_status OOA_CALL renderer_reset(ooa_renderer*, uint64_t) noexcept;
ooa_status OOA_CALL renderer_diagnostic(const ooa_renderer*, ooa_diagnostic*) noexcept;
ooa_status OOA_CALL frame_source(const ooa_frame*, uint32_t, ooa_source_view*) noexcept;
ooa_status OOA_CALL frame_issue(const ooa_frame*, uint32_t source, uint32_t index, ooa_issue_view*) noexcept;
ooa_status OOA_CALL frame_control(const ooa_frame*, uint32_t, ooa_control_view*) noexcept;
ooa_status OOA_CALL frame_gain(const ooa_frame*, uint32_t, ooa_gain_view*) noexcept;
ooa_status OOA_CALL renderer_speaker(const ooa_renderer*, uint32_t, ooa_speaker_view*) noexcept;
ooa_status OOA_CALL access_unit_probe(const ooa_probe_input*, ooa_access_unit_info*) noexcept;
ooa_status OOA_CALL iamf_presentations(const ooa_probe_input*, uint32_t* ids, uint32_t capacity, uint32_t* count) noexcept;
ooa_status OOA_CALL iamf_reader_create(const ooa_iamf_config*, ooa_iamf_reader**) noexcept;
void OOA_CALL iamf_reader_destroy(ooa_iamf_reader*) noexcept;
ooa_status OOA_CALL iamf_reader_push(ooa_iamf_reader*, const uint8_t*, uint32_t byte_count, uint32_t* consumed_bytes) noexcept;
ooa_status OOA_CALL iamf_reader_receive(ooa_iamf_reader*, ooa_frame**) noexcept;
ooa_status OOA_CALL iamf_reader_finish(ooa_iamf_reader*) noexcept;
ooa_status OOA_CALL iamf_reader_reset(ooa_iamf_reader*, const ooa_iamf_config*) noexcept;
ooa_status OOA_CALL iamf_reader_diagnostic(const ooa_iamf_reader*, ooa_diagnostic*) noexcept;
ooa_status OOA_CALL iamf_frame(const ooa_frame*, ooa_iamf_frame_view*) noexcept;
ooa_status OOA_CALL iamf_element(const ooa_frame*, uint32_t index, ooa_iamf_element_view*) noexcept;
ooa_status OOA_CALL iamf_parameter(const ooa_frame*, uint32_t scope, uint32_t owner_index, ooa_iamf_parameter_view*) noexcept;
ooa_status OOA_CALL iamf_subblock(const ooa_frame*, uint32_t scope, uint32_t owner_index, uint32_t index, ooa_iamf_subblock_view*) noexcept;
ooa_status OOA_CALL oar_create(const ooa_oar_config*, const ooa_frame*, ooa_renderer**, ooa_diagnostic*) noexcept;
ooa_status OOA_CALL oar_info(const ooa_renderer*, ooa_oar_info*) noexcept;
ooa_status OOA_CALL oar_channel(const ooa_renderer*, uint32_t index, ooa_oar_channel_view*) noexcept;
ooa_status OOA_CALL renderer_drain_audio(ooa_renderer*, const ooa_audio_buffer*, ooa_render_result*) noexcept;
ooa_status OOA_CALL adm_reader_open(const ooa_adm_input*, const ooa_adm_config*, ooa_adm_reader**, ooa_adm_diagnostic*) noexcept;
void OOA_CALL adm_reader_destroy(ooa_adm_reader*) noexcept;
ooa_status OOA_CALL adm_reader_read(ooa_adm_reader*, uint32_t max_frames, ooa_frame**, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_reader_seek(ooa_adm_reader*, uint64_t sample, uint64_t new_epoch, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_reader_position(const ooa_adm_reader*, uint64_t* sample) noexcept;
ooa_status OOA_CALL adm_reader_metadata(const ooa_adm_reader*, ooa_adm_metadata**) noexcept;
void OOA_CALL adm_metadata_release(ooa_adm_metadata*) noexcept;
ooa_status OOA_CALL adm_metadata_info(const ooa_adm_metadata*, ooa_adm_metadata_view*) noexcept;
ooa_status OOA_CALL adm_programme(const ooa_adm_metadata*, uint64_t index, ooa_adm_programme_view*) noexcept;
ooa_status OOA_CALL adm_binding(const ooa_adm_metadata*, uint64_t index, ooa_adm_binding_view*) noexcept;
ooa_status OOA_CALL adm_binding_path(const ooa_adm_metadata*, uint64_t binding_index, uint32_t kind, uint64_t index, ooa_adm_path_view*) noexcept;
ooa_status OOA_CALL adm_direct_speaker(const ooa_frame*, uint32_t element_index, ooa_adm_direct_speaker_view*) noexcept;
ooa_status OOA_CALL iamf_catalogue_create(const ooa_probe_input*, ooa_iamf_catalogue**, ooa_diagnostic*) noexcept;
void OOA_CALL iamf_catalogue_release(ooa_iamf_catalogue*) noexcept;
ooa_status OOA_CALL iamf_catalogue_info(const ooa_iamf_catalogue*, ooa_iamf_catalogue_view*) noexcept;
ooa_status OOA_CALL iamf_codec(const ooa_iamf_catalogue*, uint32_t, ooa_iamf_codec_view*) noexcept;
ooa_status OOA_CALL iamf_audio_element(const ooa_iamf_catalogue*, uint32_t, ooa_iamf_audio_element_view*) noexcept;
ooa_status OOA_CALL iamf_presentation(const ooa_iamf_catalogue*, uint32_t, ooa_iamf_presentation_view*) noexcept;
ooa_status OOA_CALL iamf_sub_mix(const ooa_iamf_catalogue*, uint32_t, uint32_t, ooa_iamf_sub_mix_view*) noexcept;
ooa_status OOA_CALL iamf_mix_element(const ooa_iamf_catalogue*, uint32_t, uint32_t, uint32_t,
                                     ooa_iamf_mix_element_view*) noexcept;
ooa_status OOA_CALL iamf_mix_layout(const ooa_iamf_catalogue*, uint32_t, uint32_t, uint32_t,
                                    ooa_iamf_layout_view*) noexcept;
ooa_status OOA_CALL iamf_mp4_open(const ooa_iamf_mp4_input*, ooa_iamf_mp4**, ooa_diagnostic*) noexcept;
void OOA_CALL iamf_mp4_release(ooa_iamf_mp4*) noexcept;
ooa_status OOA_CALL iamf_mp4_info(const ooa_iamf_mp4*, ooa_iamf_mp4_view*) noexcept;
ooa_status OOA_CALL iamf_mp4_track(const ooa_iamf_mp4*, uint32_t, ooa_iamf_mp4_track_view*) noexcept;
ooa_status OOA_CALL iamf_mp4_sample(const ooa_iamf_mp4*, uint32_t, uint64_t, ooa_iamf_mp4_sample_view*) noexcept;
ooa_status OOA_CALL iamf_mp4_edit(const ooa_iamf_mp4*, uint32_t, uint32_t, ooa_iamf_mp4_edit_view*) noexcept;
ooa_status OOA_CALL iamf_mp4_locate(const ooa_iamf_mp4*, uint32_t, uint64_t, ooa_iamf_mp4_locate_view*) noexcept;
ooa_status OOA_CALL adm_complementary_group(const ooa_adm_metadata*, uint64_t, ooa_adm_complementary_group_view*) noexcept;
ooa_status adm_screen(const ooa_adm_screen* input, ooa::AdmScreen& out);
} // namespace host
