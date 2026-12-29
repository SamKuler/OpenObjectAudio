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
    std::unique_ptr<double[]> hoa_component_gains; // Allocated only for non-unit HOA gains.
    struct MixData {
        std::vector<ooa_speaker> speakers;
        std::vector<ooa_mix_term> terms;
    };
    std::vector<MixData> mix_data;
    std::vector<ooa_layout_mix> layout_mixes;
    struct PointData {
        ooa_point_controls controls;
        std::vector<ooa_speaker> excluded;
        std::vector<ooa_point_spread> spreads;
        ooa_point_geometry geometry;
        std::vector<ooa_point_radius> radii;
    };
    std::unique_ptr<PointData> point;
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
    ooa_dts_info dts{}; // A nonzero access_unit_bytes identifies a DTS frame.
    std::vector<ooa_dts_uhd_object> uhd_objects;
    std::vector<ooa_dts_uhd_static_metadata> uhd_static_metadata;
    std::unique_ptr<ooa_dts_ace_info> ace;
    std::shared_ptr<const ooa::SceneFrame> scene;
    std::shared_ptr<const ooa::JocBoundFrame> bound;
    std::vector<ooa_signal_view> signals;
    std::vector<ooa_output_gain> output_gains;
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
ooa_status OOA_CALL ac4_slot_gains(uint32_t, const ooa_slot*, uint32_t, uint32_t,
                                    double*, uint32_t) noexcept;
void inspect_source(ooa_frame&, const std::shared_ptr<const ooa::OamdFrame>&, const ooa::JocBindingOrigin&);
void fill_info(ooa_frame_info&, const ooa::FrameInfo&);
ooa_status OOA_CALL query_capability(const ooa_capability_query*, ooa_capability_info*) noexcept;
ooa_status OOA_CALL ac4_point_gains(uint32_t, const ooa_ac4_object_update*, const ooa_ac4_zone*,
                                     double*, uint32_t) noexcept;
ooa_status OOA_CALL ac4_divergence_gains(uint32_t, const ooa_ac4_object_update*, const ooa_ac4_zone*,
                                          double, double*, uint32_t) noexcept;
ooa_status OOA_CALL ac4_width_gains(uint32_t, const ooa_ac4_object_update*, const ooa_ac4_zone*,
                                     double, const ooa_ac4_width*, double*, uint32_t) noexcept;
ooa_status OOA_CALL ac4_anchor_gains(uint32_t, const ooa_ac4_object_update*, const ooa_ac4_zone*,
                                      double, const ooa_ac4_width*, const ooa_ac4_anchor*,
                                      const ooa_ac4_screen*, double*, uint32_t) noexcept;
ooa_status OOA_CALL ac4_create(const ooa_ac4_config*, ooa_ac4_reader**) noexcept;
void OOA_CALL ac4_destroy(ooa_ac4_reader*) noexcept;
ooa_status OOA_CALL ac4_push(ooa_ac4_reader*, const uint8_t*, uint32_t, uint32_t*, ooa_ac4_block*) noexcept;
ooa_status OOA_CALL ac4_finish(ooa_ac4_reader*, ooa_ac4_block*) noexcept;
ooa_status OOA_CALL ac4_reset(ooa_ac4_reader*, uint64_t) noexcept;
ooa_status OOA_CALL ac4_diagnostic(const ooa_ac4_reader*, ooa_diagnostic*) noexcept;
ooa_status OOA_CALL ac4_playback_create(ooa_array, ooa_ac4_playback**) noexcept;
void OOA_CALL ac4_playback_destroy(ooa_ac4_playback*) noexcept;
ooa_status OOA_CALL ac4_playback_push(ooa_ac4_playback*, const uint8_t*, uint32_t, uint32_t*, ooa_ac4_interval*) noexcept;
ooa_status OOA_CALL ac4_playback_finish(ooa_ac4_playback*, ooa_ac4_interval*) noexcept;
ooa_status OOA_CALL ac4_playback_reset(ooa_ac4_playback*, uint64_t) noexcept;
ooa_status OOA_CALL ac4_playback_diagnostic(const ooa_ac4_playback*, ooa_diagnostic*) noexcept;
ooa_status OOA_CALL ac4_playback_select(ooa_ac4_playback*, uint32_t) noexcept;
ooa_status OOA_CALL mpegh_create(const ooa_mpegh_config*, ooa_mpegh_reader**) noexcept;
void OOA_CALL mpegh_destroy(ooa_mpegh_reader*) noexcept;
ooa_status OOA_CALL mpegh_push(ooa_mpegh_reader*, const uint8_t*, uint32_t, uint32_t*, ooa_mpegh_block*) noexcept;
ooa_status OOA_CALL mpegh_finish(ooa_mpegh_reader*, ooa_mpegh_block*) noexcept;
ooa_status OOA_CALL mpegh_reset(ooa_mpegh_reader*, uint64_t) noexcept;
ooa_status OOA_CALL mpegh_interaction(ooa_mpegh_reader*, ooa_mpegh_interaction*) noexcept;
ooa_status OOA_CALL mpegh_select(ooa_mpegh_reader*, const ooa_mpegh_selection*) noexcept;
ooa_status OOA_CALL mpegh_diagnostic(const ooa_mpegh_reader*, ooa_diagnostic*) noexcept;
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
ooa_status OOA_CALL render_plan_create(ooa_render_plan**) noexcept;
void OOA_CALL render_plan_destroy(ooa_render_plan*) noexcept;
ooa_status OOA_CALL query_frame_render(const ooa_frame*, const ooa_frame_render_query*, ooa_frame_render_info*) noexcept;
ooa_status OOA_CALL renderer_prepare(ooa_renderer*, const ooa_frame*, ooa_render_plan*, ooa_render_result*) noexcept;
ooa_status OOA_CALL render_plan_execute(const ooa_render_plan*, const ooa_audio_buffer*, ooa_render_result*) noexcept;
ooa_status OOA_CALL renderer_process(ooa_renderer*, const ooa_frame*, const ooa_audio_buffer*,
                                     ooa_render_result*) noexcept;
ooa_status OOA_CALL renderer_drain(ooa_renderer*, ooa_render_result*) noexcept;
ooa_status OOA_CALL renderer_reset(ooa_renderer*, uint64_t) noexcept;
ooa_status OOA_CALL binaural_filters(uint32_t, ooa_binaural_filters_view*) noexcept;
ooa_status OOA_CALL renderer_set_binaural_filters(ooa_renderer*, const char*) noexcept;
ooa_status OOA_CALL renderer_add_head_pose(ooa_renderer*, const ooa_head_pose*) noexcept;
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
ooa_status OOA_CALL oar_set_speaker_target(ooa_renderer*, uint32_t, const ooa_frame*) noexcept;
ooa_status OOA_CALL oar_channel(const ooa_renderer*, uint32_t index, ooa_oar_channel_view*) noexcept;
ooa_status OOA_CALL renderer_drain_audio(ooa_renderer*, const ooa_audio_buffer*, ooa_render_result*) noexcept;
ooa_status OOA_CALL adm_reader_open(const ooa_adm_input*, const ooa_adm_config*, ooa_adm_reader**, ooa_adm_diagnostic*) noexcept;
void OOA_CALL adm_reader_destroy(ooa_adm_reader*) noexcept;
ooa_status OOA_CALL adm_reader_read(ooa_adm_reader*, uint32_t max_frames, ooa_frame**, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_reader_seek(ooa_adm_reader*, uint64_t sample, uint64_t new_epoch, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_reader_position(const ooa_adm_reader*, uint64_t* sample) noexcept;
ooa_status OOA_CALL adm_reader_metadata(const ooa_adm_reader*, ooa_adm_metadata**) noexcept;
ooa_status OOA_CALL adm_serial_create(const ooa_adm_serial_config*, ooa_adm_serial_reader**, ooa_adm_diagnostic*) noexcept;
void OOA_CALL adm_serial_destroy(ooa_adm_serial_reader*) noexcept;
ooa_status OOA_CALL adm_serial_push(ooa_adm_serial_reader*, const uint8_t* xml, uint64_t bytes, ooa_adm_serial_view*, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_serial_read(ooa_adm_serial_reader*, const float* pcm, uint32_t max_frames, ooa_frame**, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_serial_remaining(const ooa_adm_serial_reader*, uint32_t*) noexcept;
ooa_status OOA_CALL adm_serial_reset(ooa_adm_serial_reader*) noexcept;
ooa_status OOA_CALL adm_serial_set_object_controls(ooa_adm_serial_reader*, const ooa_adm_object_control*,
                                                   uint32_t, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_serial_metadata(const ooa_adm_serial_reader*, ooa_adm_metadata**) noexcept;
ooa_status OOA_CALL adm_serial_change(const ooa_adm_serial_reader*, uint64_t index, const char** id, uint32_t* status) noexcept;
ooa_status OOA_CALL adm_serial_chunk_element(const ooa_adm_serial_reader*, uint64_t index, const char** name) noexcept;
ooa_status OOA_CALL adm_file_transports(const ooa_adm_input*, const ooa_adm_limits*, ooa_adm_transport_callback,
                                        void*, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_reader_open_multi(const ooa_adm_file_transport*, uint32_t count, const ooa_adm_config*,
                                          ooa_adm_reader**, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_serial_read_multi(ooa_adm_serial_reader*, const ooa_adm_transport_pcm*, uint32_t count,
                                          uint32_t max_frames, ooa_frame**, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_serial_write(ooa_adm_serial_reader*, const float*, uint32_t max_frames,
                                     uint32_t* consumed, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_serial_write_multi(ooa_adm_serial_reader*, const ooa_adm_transport_pcm*, uint32_t count,
                                           uint32_t max_frames, uint32_t* consumed, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_serial_pull(ooa_adm_serial_reader*, uint32_t max_frames, ooa_frame**,
                                    ooa_adm_metadata**, ooa_adm_diagnostic*) noexcept;
ooa_status OOA_CALL adm_serial_finish(ooa_adm_serial_reader*, ooa_adm_diagnostic*) noexcept;
void OOA_CALL adm_metadata_release(ooa_adm_metadata*) noexcept;
ooa_status OOA_CALL adm_metadata_info(const ooa_adm_metadata*, ooa_adm_metadata_view*) noexcept;
ooa_status OOA_CALL adm_programme(const ooa_adm_metadata*, uint64_t index, ooa_adm_programme_view*) noexcept;
ooa_status OOA_CALL adm_binding(const ooa_adm_metadata*, uint64_t index, ooa_adm_binding_view*) noexcept;
ooa_status OOA_CALL adm_matrix_term(const ooa_adm_metadata*, uint64_t, uint64_t, ooa_adm_matrix_term_view*) noexcept;
ooa_status OOA_CALL adm_matrix_bus(const ooa_adm_metadata*, uint64_t, uint64_t, ooa_adm_matrix_bus_view*) noexcept;
ooa_status OOA_CALL adm_matrix_bus_term(const ooa_adm_metadata*, uint64_t, uint64_t, uint64_t, ooa_adm_matrix_term_view*) noexcept;
ooa_status OOA_CALL adm_matrix_bus_block(const ooa_adm_metadata*, uint64_t, uint64_t, uint64_t, ooa_adm_matrix_block_view*) noexcept;
ooa_status OOA_CALL adm_matrix_block(const ooa_adm_metadata*, uint64_t, uint64_t, ooa_adm_matrix_block_view*) noexcept;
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
ooa_status render_target(const ooa_render_config&, ooa::SpeakerLayout&);
constexpr bool dts_uhd_flags(uint32_t flags) {
    constexpr uint32_t indices = OOA_DTS_UHD_INDEX_LAST | OOA_DTS_UHD_INDEX_COUNT;
    constexpr uint32_t scales = OOA_DTS_UHD_SCALE_TABLE_25 | OOA_DTS_UHD_SCALE_TEXT_19;
    constexpr uint32_t choices = OOA_DTS_SELECT_OBJECTS | OOA_DTS_SELECT_UHD_PRESENTATION;
    constexpr uint32_t points = OOA_DTS_UHD_NEW_POINT_DEFAULTS | OOA_DTS_UHD_NEW_POINT_START;
    return !(flags & ~(indices | scales | choices | points | OOA_DTS_UHD_BED_MASK_ORDER)) &&
           (flags & points) != points && (flags & choices) != choices &&
           (flags & indices) != indices && (flags & scales) != scales;
}
ooa_status OOA_CALL dts_clone(const ooa_dts_reader*, uint64_t, ooa_dts_reader**) noexcept;
ooa_status OOA_CALL renderer_clone(const ooa_renderer*, uint64_t, ooa_renderer**) noexcept;
ooa_status OOA_CALL dts_preroll(ooa_dts_reader*, const uint8_t*, uint32_t) noexcept;
ooa_status OOA_CALL dts_create(const ooa_dts_config*, ooa_dts_reader**) noexcept;
void OOA_CALL dts_destroy(ooa_dts_reader*) noexcept;
ooa_status OOA_CALL dts_push(ooa_dts_reader*, const uint8_t*, uint32_t, uint32_t*, ooa_frame**) noexcept;
ooa_status OOA_CALL dts_finish(ooa_dts_reader*, ooa_frame**) noexcept;
ooa_status OOA_CALL dts_reset(ooa_dts_reader*, uint64_t, int64_t, uint64_t) noexcept;
ooa_status OOA_CALL dts_diagnostic(const ooa_dts_reader*, ooa_diagnostic*) noexcept;
ooa_status OOA_CALL dts_uhd_find_sync(const uint8_t*, uint32_t, uint32_t, ooa_dts_uhd_sync*) noexcept;
ooa_status OOA_CALL dts_uhd_recover_sync(const uint8_t*, uint32_t, uint32_t, uint32_t, ooa_dts_uhd_sync*) noexcept;
ooa_status OOA_CALL dts_frame_info(const ooa_frame*, ooa_dts_info*) noexcept;
ooa_status OOA_CALL dts_ace_frame_info(const ooa_frame*, ooa_dts_ace_info*) noexcept;
ooa_status OOA_CALL truehd_feed_create(const ooa_truehd_feed_config*, ooa_truehd_feed**) noexcept;
void OOA_CALL truehd_feed_destroy(ooa_truehd_feed*) noexcept;
ooa_status OOA_CALL truehd_feed_initialize(ooa_truehd_feed*, const uint8_t*, uint32_t byte_count, uint32_t track_id, ooa_truehd_feed_format*) noexcept;
ooa_status OOA_CALL truehd_feed_schedule(ooa_truehd_feed*, uint64_t segment, uint32_t discontinuity) noexcept;
ooa_status OOA_CALL truehd_feed_finish(ooa_truehd_feed*) noexcept;
ooa_status OOA_CALL truehd_feed_next_request(ooa_truehd_feed*, ooa_truehd_feed_request*) noexcept;
ooa_status OOA_CALL truehd_feed_deliver(ooa_truehd_feed*, uint64_t ticket, const uint8_t*, uint32_t byte_count, uint32_t mode) noexcept;
ooa_status OOA_CALL truehd_feed_fail(ooa_truehd_feed*, uint64_t ticket) noexcept;
ooa_status OOA_CALL truehd_feed_cancel(ooa_truehd_feed*, uint64_t ticket) noexcept;
ooa_status OOA_CALL truehd_feed_drop_from(ooa_truehd_feed*, uint64_t segment) noexcept;
ooa_status OOA_CALL truehd_feed_next_unit(ooa_truehd_feed*, ooa_truehd_feed_unit*) noexcept;
ooa_status OOA_CALL truehd_feed_info(const ooa_truehd_feed*, ooa_truehd_feed_info*) noexcept;
ooa_status OOA_CALL truehd_create(const ooa_truehd_config*, ooa_truehd_reader**) noexcept;
void OOA_CALL truehd_destroy(ooa_truehd_reader*) noexcept;
ooa_status OOA_CALL truehd_push(ooa_truehd_reader*, const uint8_t*, uint32_t, uint32_t*, ooa_truehd_block*) noexcept;
ooa_status OOA_CALL truehd_finish(ooa_truehd_reader*, ooa_truehd_block*) noexcept;
ooa_status OOA_CALL truehd_reset(ooa_truehd_reader*, uint64_t) noexcept;
ooa_status OOA_CALL truehd_clone(const ooa_truehd_reader*, uint64_t, ooa_truehd_reader**) noexcept;
ooa_status OOA_CALL truehd_diagnostic(const ooa_truehd_reader*, ooa_diagnostic*) noexcept;
ooa_status OOA_CALL truehd_add_head_pose(ooa_truehd_reader*, const ooa_head_pose*) noexcept;
} // namespace host
