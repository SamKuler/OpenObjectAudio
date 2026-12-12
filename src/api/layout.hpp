// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <ooa/ooa.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <limits>

namespace host {
// Copy up to the last complete ABI field, including padding before it.
template<size_t N> uint32_t last_complete(const uint32_t (&ends)[N], uint32_t cap) {
    const auto end = std::upper_bound(ends, ends + N, cap);
    return end == ends ? 0 : end[-1];
}
template<class T> inline uint32_t prefix(uint32_t capacity);
#define OOA_FIELD_END(f) (offsetof(T, f) + sizeof(T::f))
#define OOA_LAYOUT(type, ...)                                           \
    template<> inline uint32_t prefix<type>(uint32_t capacity) {         \
        using T = type;                                                 \
        if (capacity >= sizeof(T)) return sizeof(T);                    \
        constexpr uint32_t ends[] = { __VA_ARGS__ };                    \
        return last_complete(ends, capacity);                           \
    }
OOA_LAYOUT(ooa_capability_query,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(feature), OOA_FIELD_END(required_flags),
    OOA_FIELD_END(native_profile_known), OOA_FIELD_END(native_profile))
OOA_LAYOUT(ooa_capability_info,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size), OOA_FIELD_END(supported),
    OOA_FIELD_END(library_version), OOA_FIELD_END(native_render_profile_known), OOA_FIELD_END(native_render_profile))
OOA_LAYOUT(ooa_decoder_config,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(required_flags), OOA_FIELD_END(input_mode), OOA_FIELD_END(intent),
    OOA_FIELD_END(presentation_source_id), OOA_FIELD_END(clip_policy), OOA_FIELD_END(epoch))
OOA_LAYOUT(ooa_input,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(required_flags), OOA_FIELD_END(bytes), OOA_FIELD_END(byte_count),
    OOA_FIELD_END(epoch), OOA_FIELD_END(offset_known), OOA_FIELD_END(source_byte_offset), OOA_FIELD_END(pts),
    OOA_FIELD_END(dts))
OOA_LAYOUT(ooa_speaker,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(role), OOA_FIELD_END(custom_id), OOA_FIELD_END(position_known),
    OOA_FIELD_END(azimuth), OOA_FIELD_END(elevation), OOA_FIELD_END(distance))
OOA_LAYOUT(ooa_speaker_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size), OOA_FIELD_END(speaker))
OOA_LAYOUT(ooa_stream_config,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size), OOA_FIELD_END(config_id),
    OOA_FIELD_END(epoch), OOA_FIELD_END(access_unit), OOA_FIELD_END(source_byte_offset),
    OOA_FIELD_END(start_sample), OOA_FIELD_END(sample_rate), OOA_FIELD_END(presentation_source_id),
    OOA_FIELD_END(profile), OOA_FIELD_END(max_block_samples), OOA_FIELD_END(signal_count),
    OOA_FIELD_END(element_count), OOA_FIELD_END(speakers), OOA_FIELD_END(pts), OOA_FIELD_END(delay_samples),
    OOA_FIELD_END(tail_samples), OOA_FIELD_END(presentation_id), OOA_FIELD_END(downmix_known),
    OOA_FIELD_END(downmix_config), OOA_FIELD_END(signal_profile_known), OOA_FIELD_END(signal_profile),
    OOA_FIELD_END(slots), OOA_FIELD_END(slot_count))
OOA_LAYOUT(ooa_diagnostic,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size), OOA_FIELD_END(status),
    OOA_FIELD_END(stage), OOA_FIELD_END(detail), OOA_FIELD_END(epoch), OOA_FIELD_END(byte_known),
    OOA_FIELD_END(bit_known), OOA_FIELD_END(au_known), OOA_FIELD_END(sample_known),
    OOA_FIELD_END(source_byte_offset), OOA_FIELD_END(source_bit_offset), OOA_FIELD_END(access_unit),
    OOA_FIELD_END(sample), OOA_FIELD_END(message), OOA_FIELD_END(element_known), OOA_FIELD_END(slot_known),
    OOA_FIELD_END(issue_known), OOA_FIELD_END(origin_known), OOA_FIELD_END(element_index),
    OOA_FIELD_END(slot_index), OOA_FIELD_END(issue_bit), OOA_FIELD_END(native_issue),
    OOA_FIELD_END(property_origin), OOA_FIELD_END(backend_known), OOA_FIELD_END(backend_stage),
    OOA_FIELD_END(backend_status), OOA_FIELD_END(backend_detail))
OOA_LAYOUT(ooa_frame_info,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size), OOA_FIELD_END(epoch),
    OOA_FIELD_END(sample_rate), OOA_FIELD_END(sample_count), OOA_FIELD_END(start_sample),
    OOA_FIELD_END(codec_valid), OOA_FIELD_END(profile), OOA_FIELD_END(signal_count), OOA_FIELD_END(element_count),
    OOA_FIELD_END(update_count), OOA_FIELD_END(blob_count), OOA_FIELD_END(access_unit),
    OOA_FIELD_END(source_byte_offset), OOA_FIELD_END(pts), OOA_FIELD_END(dts), OOA_FIELD_END(source_known),
    OOA_FIELD_END(intent), OOA_FIELD_END(presentation_source_id), OOA_FIELD_END(filter_tail),
    OOA_FIELD_END(delay_samples), OOA_FIELD_END(tail_samples), OOA_FIELD_END(source_count),
    OOA_FIELD_END(control_count), OOA_FIELD_END(gain_count), OOA_FIELD_END(base_decoded),
    OOA_FIELD_END(joc_decoded), OOA_FIELD_END(oamd_decoded), OOA_FIELD_END(signals_reconstructed),
    OOA_FIELD_END(scene_bound), OOA_FIELD_END(sequence), OOA_FIELD_END(config_id), OOA_FIELD_END(presentation_id),
    OOA_FIELD_END(carrier_status), OOA_FIELD_END(strict_wrapper), OOA_FIELD_END(carrier_timing_known),
    OOA_FIELD_END(carrier_timing), OOA_FIELD_END(downmix_known), OOA_FIELD_END(downmix_config),
    OOA_FIELD_END(signal_profile), OOA_FIELD_END(source_pts), OOA_FIELD_END(joc_error_known),
    OOA_FIELD_END(joc_error), OOA_FIELD_END(oamd_error_known), OOA_FIELD_END(oamd_error),
    OOA_FIELD_END(inspect_joc_source), OOA_FIELD_END(inspect_oamd_source), OOA_FIELD_END(eac3_extension_type_a))
OOA_LAYOUT(ooa_signal_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size), OOA_FIELD_END(signal_id),
    OOA_FIELD_END(samples), OOA_FIELD_END(sample_count), OOA_FIELD_END(sample_stride))
OOA_LAYOUT(ooa_element_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(element_id), OOA_FIELD_END(kind), OOA_FIELD_END(surround_side_pair), OOA_FIELD_END(signal_ids),
    OOA_FIELD_END(signal_count), OOA_FIELD_END(speakers), OOA_FIELD_END(bed_instance), OOA_FIELD_END(bed_role),
    OOA_FIELD_END(isf_format), OOA_FIELD_END(isf_ring), OOA_FIELD_END(isf_number), OOA_FIELD_END(dynamic_ordinal),
    OOA_FIELD_END(lfe_bypass), OOA_FIELD_END(joc_row), OOA_FIELD_END(iamf_gains), OOA_FIELD_END(hoa_components),
    OOA_FIELD_END(hoa_normalization), OOA_FIELD_END(reserved_hoa))
OOA_LAYOUT(ooa_motion,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(kind), OOA_FIELD_END(begin_sample), OOA_FIELD_END(end_sample),
    OOA_FIELD_END(first), OOA_FIELD_END(last), OOA_FIELD_END(begin_fraction), OOA_FIELD_END(end_fraction),
    OOA_FIELD_END(first_extent), OOA_FIELD_END(last_extent), OOA_FIELD_END(first_params),
    OOA_FIELD_END(last_params), OOA_FIELD_END(first_diffuse), OOA_FIELD_END(last_diffuse),
    OOA_FIELD_END(iamf_position))
OOA_LAYOUT(ooa_iamf_position,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(coordinates), OOA_FIELD_END(values))
OOA_LAYOUT(ooa_iamf_gain_subblock,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(reserved), OOA_FIELD_END(begin_sample), OOA_FIELD_END(end_sample),
    OOA_FIELD_END(gain_db))
OOA_LAYOUT(ooa_iamf_gain_track,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(reserved), OOA_FIELD_END(subblocks))
OOA_LAYOUT(ooa_hoa_component,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(order), OOA_FIELD_END(degree), OOA_FIELD_END(reserved))
OOA_LAYOUT(ooa_adm_object_params,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(channel_lock), OOA_FIELD_END(max_distance_known),
    OOA_FIELD_END(reserved), OOA_FIELD_END(max_distance), OOA_FIELD_END(divergence),
    OOA_FIELD_END(azimuth_range), OOA_FIELD_END(zones), OOA_FIELD_END(screen_ref),
    OOA_FIELD_END(screen_edge_horizontal), OOA_FIELD_END(screen_edge_vertical), OOA_FIELD_END(screen_reserved),
    OOA_FIELD_END(reference_screen))
OOA_LAYOUT(ooa_adm_screen,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(kind), OOA_FIELD_END(aspect_ratio), OOA_FIELD_END(azimuth),
    OOA_FIELD_END(elevation), OOA_FIELD_END(distance), OOA_FIELD_END(width_azimuth), OOA_FIELD_END(centre),
    OOA_FIELD_END(width_x))
OOA_LAYOUT(ooa_adm_zone,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(kind), OOA_FIELD_END(min_elevation), OOA_FIELD_END(max_elevation),
    OOA_FIELD_END(min_azimuth), OOA_FIELD_END(max_azimuth), OOA_FIELD_END(min_x), OOA_FIELD_END(max_x),
    OOA_FIELD_END(min_y), OOA_FIELD_END(max_y), OOA_FIELD_END(min_z), OOA_FIELD_END(max_z))
OOA_LAYOUT(ooa_update_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(element_id), OOA_FIELD_END(kind), OOA_FIELD_END(activation), OOA_FIELD_END(begin_sample),
    OOA_FIELD_END(end_sample), OOA_FIELD_END(first), OOA_FIELD_END(last), OOA_FIELD_END(source_index),
    OOA_FIELD_END(native_element_index), OOA_FIELD_END(native_update_index), OOA_FIELD_END(slot_index),
    OOA_FIELD_END(block_offset_factor), OOA_FIELD_END(payload_sample_offset), OOA_FIELD_END(ramp_samples),
    OOA_FIELD_END(native_state), OOA_FIELD_END(effective_state), OOA_FIELD_END(absolute_time_known),
    OOA_FIELD_END(slot_known), OOA_FIELD_END(slot),
    OOA_FIELD_END(begin_fraction), OOA_FIELD_END(end_fraction),
    OOA_FIELD_END(first_extent), OOA_FIELD_END(last_extent), OOA_FIELD_END(first_params),
    OOA_FIELD_END(last_params), OOA_FIELD_END(first_diffuse), OOA_FIELD_END(last_diffuse),
    OOA_FIELD_END(iamf_position))
OOA_LAYOUT(ooa_blob_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(format_namespace), OOA_FIELD_END(version), OOA_FIELD_END(payload_id), OOA_FIELD_END(access_unit),
    OOA_FIELD_END(source_byte_offset), OOA_FIELD_END(source_bit_offset), OOA_FIELD_END(bit_count),
    OOA_FIELD_END(bytes), OOA_FIELD_END(byte_count), OOA_FIELD_END(word_swapped))
OOA_LAYOUT(ooa_source_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(access_unit), OOA_FIELD_END(source_byte_offset), OOA_FIELD_END(source_bit_offset),
    OOA_FIELD_END(applies_at), OOA_FIELD_END(coverage_end), OOA_FIELD_END(coverage_end_known),
    OOA_FIELD_END(word_swapped), OOA_FIELD_END(audio_owner), OOA_FIELD_END(intersects_frame),
    OOA_FIELD_END(prior_unknown_coverage), OOA_FIELD_END(object_count), OOA_FIELD_END(dynamic_count),
    OOA_FIELD_END(distribute_bed_channels), OOA_FIELD_END(alternate_ids_present), OOA_FIELD_END(payload),
    OOA_FIELD_END(payload_bytes), OOA_FIELD_END(issue_count), OOA_FIELD_END(applies_at_known),
    OOA_FIELD_END(sample_offset_known), OOA_FIELD_END(sample_offset), OOA_FIELD_END(duration_known),
    OOA_FIELD_END(group_id_known), OOA_FIELD_END(duration), OOA_FIELD_END(group_id),
    OOA_FIELD_END(codec_data_known), OOA_FIELD_END(codec_data), OOA_FIELD_END(discard_unknown),
    OOA_FIELD_END(frame_aligned_known), OOA_FIELD_END(frame_aligned), OOA_FIELD_END(create_duplicate),
    OOA_FIELD_END(remove_duplicate), OOA_FIELD_END(priority_known), OOA_FIELD_END(priority),
    OOA_FIELD_END(proc_allowed_known), OOA_FIELD_END(proc_allowed), OOA_FIELD_END(content_description),
    OOA_FIELD_END(dynamic_only), OOA_FIELD_END(lfe_present), OOA_FIELD_END(isf_format_known),
    OOA_FIELD_END(isf_format), OOA_FIELD_END(reserved_bit_offset), OOA_FIELD_END(reserved_bit_count))
OOA_LAYOUT(ooa_issue_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size), OOA_FIELD_END(issue),
    OOA_FIELD_END(payload_bit))
OOA_LAYOUT(ooa_control_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(source_index), OOA_FIELD_END(native_element_index), OOA_FIELD_END(id),
    OOA_FIELD_END(alternate_id), OOA_FIELD_END(discard_unknown), OOA_FIELD_END(body_bit_offset),
    OOA_FIELD_END(body_bit_count), OOA_FIELD_END(trim_present), OOA_FIELD_END(warp_mode), OOA_FIELD_END(trim_mode),
    OOA_FIELD_END(trim_reserved), OOA_FIELD_END(trim_configs), OOA_FIELD_END(trim_count),
    OOA_FIELD_END(disable_for_object), OOA_FIELD_END(disable_count))
OOA_LAYOUT(ooa_gain_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size), OOA_FIELD_END(kind),
    OOA_FIELD_END(applied), OOA_FIELD_END(policy), OOA_FIELD_END(linear), OOA_FIELD_END(raw_x),
    OOA_FIELD_END(raw_y), OOA_FIELD_END(ramp_known), OOA_FIELD_END(start_linear), OOA_FIELD_END(begin_sample),
    OOA_FIELD_END(end_sample), OOA_FIELD_END(parameter_known), OOA_FIELD_END(parameter))
OOA_LAYOUT(ooa_plane_desc,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(signal_id), OOA_FIELD_END(samples), OOA_FIELD_END(sample_stride))
OOA_LAYOUT(ooa_element_desc,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(kind), OOA_FIELD_END(element_id), OOA_FIELD_END(signal_ids),
    OOA_FIELD_END(signal_count), OOA_FIELD_END(speakers), OOA_FIELD_END(motions), OOA_FIELD_END(surround_side_pair),
    OOA_FIELD_END(adm_direct_speaker), OOA_FIELD_END(iamf_gains), OOA_FIELD_END(hoa_components),
    OOA_FIELD_END(hoa_normalization), OOA_FIELD_END(reserved_hoa))
OOA_LAYOUT(ooa_adm_direct_speaker_desc,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(reserved), OOA_FIELD_END(azimuth), OOA_FIELD_END(elevation),
    OOA_FIELD_END(distance), OOA_FIELD_END(gain), OOA_FIELD_END(azimuth_min), OOA_FIELD_END(azimuth_max),
    OOA_FIELD_END(elevation_min), OOA_FIELD_END(elevation_max), OOA_FIELD_END(distance_min),
    OOA_FIELD_END(distance_max), OOA_FIELD_END(low_pass), OOA_FIELD_END(high_pass),
    OOA_FIELD_END(common_pack_id), OOA_FIELD_END(speaker_labels), OOA_FIELD_END(speaker_label_count),
    OOA_FIELD_END(cartesian), OOA_FIELD_END(cartesian_reserved), OOA_FIELD_END(cartesian_position), OOA_FIELD_END(gain_ramp),
    OOA_FIELD_END(gain_ramp_reserved), OOA_FIELD_END(ramp_begin_sample), OOA_FIELD_END(ramp_end_sample),
    OOA_FIELD_END(ramp_begin_fraction), OOA_FIELD_END(ramp_end_fraction), OOA_FIELD_END(ramp_first_gain),
    OOA_FIELD_END(screen_edge_horizontal), OOA_FIELD_END(screen_edge_vertical))
OOA_LAYOUT(ooa_frame_desc,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(required_flags), OOA_FIELD_END(epoch), OOA_FIELD_END(sample_rate),
    OOA_FIELD_END(sample_count), OOA_FIELD_END(start_sample), OOA_FIELD_END(codec_valid), OOA_FIELD_END(planes),
    OOA_FIELD_END(elements))
OOA_LAYOUT(ooa_render_config,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(required_flags), OOA_FIELD_END(profile), OOA_FIELD_END(sample_rate),
    OOA_FIELD_END(epoch), OOA_FIELD_END(layout), OOA_FIELD_END(speakers), OOA_FIELD_END(screen_known),
    OOA_FIELD_END(screen_bottom_left), OOA_FIELD_END(screen_width), OOA_FIELD_END(screen_height),
    OOA_FIELD_END(cold_start_first_target), OOA_FIELD_END(native_profile_known), OOA_FIELD_END(native_profile),
    OOA_FIELD_END(adm_screen_mode), OOA_FIELD_END(adm_screen_reserved), OOA_FIELD_END(adm_screen),
    OOA_FIELD_END(decorrelation), OOA_FIELD_END(decorrelation_reserved))
OOA_LAYOUT(ooa_audio_buffer,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(channel_count), OOA_FIELD_END(frame_capacity), OOA_FIELD_END(planes),
    OOA_FIELD_END(sample_strides))
OOA_LAYOUT(ooa_render_result,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(required_frames), OOA_FIELD_END(committed_frames), OOA_FIELD_END(output_frames),
    OOA_FIELD_END(start_sample), OOA_FIELD_END(epoch), OOA_FIELD_END(codec_valid), OOA_FIELD_END(delay_samples),
    OOA_FIELD_END(filter_tail), OOA_FIELD_END(native_profile_known), OOA_FIELD_END(native_profile))
OOA_LAYOUT(ooa_api_v1,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size), OOA_FIELD_END(abi_major),
    OOA_FIELD_END(abi_minor), OOA_FIELD_END(reserved), OOA_FIELD_END(query_capability),
    OOA_FIELD_END(decoder_create), OOA_FIELD_END(decoder_destroy), OOA_FIELD_END(decoder_push),
    OOA_FIELD_END(decoder_receive), OOA_FIELD_END(decoder_finish), OOA_FIELD_END(decoder_reset),
    OOA_FIELD_END(decoder_pending_config), OOA_FIELD_END(decoder_accept_config), OOA_FIELD_END(decoder_diagnostic),
    OOA_FIELD_END(frame_create), OOA_FIELD_END(frame_retain), OOA_FIELD_END(frame_release),
    OOA_FIELD_END(frame_info), OOA_FIELD_END(frame_signal), OOA_FIELD_END(frame_element),
    OOA_FIELD_END(frame_update), OOA_FIELD_END(frame_blob), OOA_FIELD_END(renderer_create),
    OOA_FIELD_END(renderer_destroy), OOA_FIELD_END(renderer_process), OOA_FIELD_END(renderer_drain),
    OOA_FIELD_END(renderer_reset), OOA_FIELD_END(renderer_diagnostic), OOA_FIELD_END(frame_source),
    OOA_FIELD_END(frame_issue), OOA_FIELD_END(frame_control), OOA_FIELD_END(frame_gain),
    OOA_FIELD_END(renderer_speaker), OOA_FIELD_END(access_unit_probe),
    OOA_FIELD_END(iamf_presentations),
    OOA_FIELD_END(iamf_reader_create),
    OOA_FIELD_END(iamf_reader_destroy),
    OOA_FIELD_END(iamf_reader_push),
    OOA_FIELD_END(iamf_reader_receive),
    OOA_FIELD_END(iamf_reader_finish),
    OOA_FIELD_END(iamf_reader_reset),
    OOA_FIELD_END(iamf_reader_diagnostic),
    OOA_FIELD_END(iamf_frame),
    OOA_FIELD_END(iamf_element),
    OOA_FIELD_END(iamf_parameter),
    OOA_FIELD_END(iamf_subblock),
    OOA_FIELD_END(oar_create),
    OOA_FIELD_END(oar_info),
    OOA_FIELD_END(oar_channel),
    OOA_FIELD_END(renderer_drain_audio),
    OOA_FIELD_END(adm_reader_open),
    OOA_FIELD_END(adm_reader_destroy),
    OOA_FIELD_END(adm_reader_read),
    OOA_FIELD_END(adm_reader_seek),
    OOA_FIELD_END(adm_reader_position),
    OOA_FIELD_END(adm_reader_metadata),
    OOA_FIELD_END(adm_metadata_release),
    OOA_FIELD_END(adm_metadata_info),
    OOA_FIELD_END(adm_programme),
    OOA_FIELD_END(adm_binding),
    OOA_FIELD_END(adm_binding_path),
    OOA_FIELD_END(adm_direct_speaker),
    OOA_FIELD_END(iamf_catalogue_create),
    OOA_FIELD_END(iamf_catalogue_release),
    OOA_FIELD_END(iamf_catalogue_info),
    OOA_FIELD_END(iamf_codec),
    OOA_FIELD_END(iamf_audio_element),
    OOA_FIELD_END(iamf_presentation),
    OOA_FIELD_END(iamf_sub_mix),
    OOA_FIELD_END(iamf_mix_element),
    OOA_FIELD_END(iamf_mix_layout),
    OOA_FIELD_END(iamf_mp4_open),
    OOA_FIELD_END(iamf_mp4_release),
    OOA_FIELD_END(iamf_mp4_info),
    OOA_FIELD_END(iamf_mp4_track),
    OOA_FIELD_END(iamf_mp4_sample),
    OOA_FIELD_END(iamf_mp4_edit),
    OOA_FIELD_END(iamf_mp4_locate),
    OOA_FIELD_END(adm_complementary_group))
OOA_LAYOUT(ooa_probe_input,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(required_flags), OOA_FIELD_END(bytes), OOA_FIELD_END(byte_count),
    OOA_FIELD_END(at_end), OOA_FIELD_END(reserved))
OOA_LAYOUT(ooa_access_unit_info,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size), OOA_FIELD_END(byte_count),
    OOA_FIELD_END(sample_rate), OOA_FIELD_END(sample_count), OOA_FIELD_END(syncframe_count),
    OOA_FIELD_END(time_groups), OOA_FIELD_END(programme_count), OOA_FIELD_END(dependent_substreams),
    OOA_FIELD_END(programmes), OOA_FIELD_END(error_byte_offset))
OOA_LAYOUT(ooa_iamf_config,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(required_flags), OOA_FIELD_END(presentation_id_known),
    OOA_FIELD_END(presentation_id), OOA_FIELD_END(epoch), OOA_FIELD_END(start_sample),
    OOA_FIELD_END(playback_sound_system_known), OOA_FIELD_END(playback_sound_system))
OOA_LAYOUT(ooa_iamf_frame_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(element_count), OOA_FIELD_END(sub_mix_count), OOA_FIELD_END(binding_status),
    OOA_FIELD_END(binding_message))
OOA_LAYOUT(ooa_iamf_element_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(element_id), OOA_FIELD_END(type), OOA_FIELD_END(sub_mix),
    OOA_FIELD_END(first_signal), OOA_FIELD_END(signal_count), OOA_FIELD_END(loudspeaker_layout_known),
    OOA_FIELD_END(loudspeaker_layout), OOA_FIELD_END(headphones_rendering_mode), OOA_FIELD_END(binaural_filter_profile),
    OOA_FIELD_END(position_known), OOA_FIELD_END(gain_offset_known), OOA_FIELD_END(gain_offset_db))
OOA_LAYOUT(ooa_iamf_parameter_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(id), OOA_FIELD_END(rate), OOA_FIELD_END(type),
    OOA_FIELD_END(defaulted), OOA_FIELD_END(subblock_count))
OOA_LAYOUT(ooa_iamf_subblock_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(begin_sample), OOA_FIELD_END(end_sample), OOA_FIELD_END(block_start_sample),
    OOA_FIELD_END(begin_tick), OOA_FIELD_END(duration_ticks), OOA_FIELD_END(animation),
    OOA_FIELD_END(count), OOA_FIELD_END(values), OOA_FIELD_END(control_samples))
OOA_LAYOUT(ooa_oar_config,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(required_flags), OOA_FIELD_END(target),
    OOA_FIELD_END(position_unit_samples))
OOA_LAYOUT(ooa_oar_info,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(channel_count), OOA_FIELD_END(delay_samples), OOA_FIELD_END(tail_samples),
    OOA_FIELD_END(position_update_samples))
OOA_LAYOUT(ooa_oar_channel_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(name), OOA_FIELD_END(speaker_known), OOA_FIELD_END(speaker))
OOA_LAYOUT(ooa_adm_input,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(required_flags), OOA_FIELD_END(context),
    OOA_FIELD_END(read_at), OOA_FIELD_END(byte_count))
OOA_LAYOUT(ooa_adm_limits,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(max_axml_bytes),
    OOA_FIELD_END(max_xml_expanded_name_bytes), OOA_FIELD_END(max_xml_nodes),
    OOA_FIELD_END(max_xml_depth), OOA_FIELD_END(max_graph_depth), OOA_FIELD_END(max_expanded_paths),
    OOA_FIELD_END(max_time_digits), OOA_FIELD_END(max_binding_work), OOA_FIELD_END(max_compiled_blocks),
    OOA_FIELD_END(max_compiled_items), OOA_FIELD_END(max_endpoint_checks),
    OOA_FIELD_END(max_frame_metadata_bytes), OOA_FIELD_END(max_container_chunks),
    OOA_FIELD_END(max_chna_slots), OOA_FIELD_END(max_ds64_entries),
    OOA_FIELD_END(max_pcm_bytes_per_read))
OOA_LAYOUT(ooa_adm_config,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(required_flags), OOA_FIELD_END(programme_id),
    OOA_FIELD_END(epoch), OOA_FIELD_END(limits), OOA_FIELD_END(complementary_objects),
    OOA_FIELD_END(complementary_object_count), OOA_FIELD_END(complementary_reserved))
OOA_LAYOUT(ooa_adm_complementary_group_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(members), OOA_FIELD_END(member_count), OOA_FIELD_END(selected))
OOA_LAYOUT(ooa_adm_diagnostic,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(status), OOA_FIELD_END(stage), OOA_FIELD_END(byte_known),
    OOA_FIELD_END(xml_line_known), OOA_FIELD_END(xml_column_known), OOA_FIELD_END(chna_row_known),
    OOA_FIELD_END(byte_offset), OOA_FIELD_END(xml_line), OOA_FIELD_END(xml_column),
    OOA_FIELD_END(chna_row), OOA_FIELD_END(message_bytes), OOA_FIELD_END(message))
OOA_LAYOUT(ooa_adm_metadata_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(sample_rate), OOA_FIELD_END(channels), OOA_FIELD_END(bits_per_sample),
    OOA_FIELD_END(declared_programme_frames_known), OOA_FIELD_END(explicit_version_known),
    OOA_FIELD_END(explicit_version), OOA_FIELD_END(source_frames), OOA_FIELD_END(readable_frames),
    OOA_FIELD_END(declared_programme_frames), OOA_FIELD_END(programme_count),
    OOA_FIELD_END(element_count), OOA_FIELD_END(profile), OOA_FIELD_END(selected_programme),
    OOA_FIELD_END(axml), OOA_FIELD_END(axml_bytes), OOA_FIELD_END(sample_format),
    OOA_FIELD_END(valid_bits_per_sample), OOA_FIELD_END(diffuse), OOA_FIELD_END(diffuse_reserved),
    OOA_FIELD_END(complementary_group_count))
OOA_LAYOUT(ooa_adm_programme_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(id), OOA_FIELD_END(name), OOA_FIELD_END(start), OOA_FIELD_END(end))
OOA_LAYOUT(ooa_adm_binding_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(element_id), OOA_FIELD_END(signal_id), OOA_FIELD_END(content_id),
    OOA_FIELD_END(channel_id), OOA_FIELD_END(uid), OOA_FIELD_END(content_occurrence),
    OOA_FIELD_END(object_path_count), OOA_FIELD_END(pack_path_count), OOA_FIELD_END(pack_instance),
    OOA_FIELD_END(slot), OOA_FIELD_END(physical_track_known), OOA_FIELD_END(physical_track),
    OOA_FIELD_END(chna_row_known), OOA_FIELD_END(chna_row))
OOA_LAYOUT(ooa_adm_path_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(id), OOA_FIELD_END(occurrence), OOA_FIELD_END(alternative_value_set))
OOA_LAYOUT(ooa_adm_direct_speaker_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(signal_id), OOA_FIELD_END(azimuth), OOA_FIELD_END(elevation), OOA_FIELD_END(distance),
    OOA_FIELD_END(gain), OOA_FIELD_END(azimuth_min), OOA_FIELD_END(azimuth_max),
    OOA_FIELD_END(elevation_min), OOA_FIELD_END(elevation_max), OOA_FIELD_END(distance_min),
    OOA_FIELD_END(distance_max), OOA_FIELD_END(low_pass), OOA_FIELD_END(high_pass),
    OOA_FIELD_END(common_pack_id), OOA_FIELD_END(speaker_labels), OOA_FIELD_END(speaker_label_count),
    OOA_FIELD_END(cartesian), OOA_FIELD_END(cartesian_reserved), OOA_FIELD_END(cartesian_position), OOA_FIELD_END(gain_ramp),
    OOA_FIELD_END(gain_ramp_reserved), OOA_FIELD_END(ramp_begin_sample), OOA_FIELD_END(ramp_end_sample),
    OOA_FIELD_END(ramp_begin_fraction), OOA_FIELD_END(ramp_end_fraction), OOA_FIELD_END(ramp_first_gain),
    OOA_FIELD_END(screen_edge_horizontal), OOA_FIELD_END(screen_edge_vertical))
OOA_LAYOUT(ooa_iamf_catalogue_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(primary_profile), OOA_FIELD_END(additional_profile), OOA_FIELD_END(codec_count),
    OOA_FIELD_END(element_count), OOA_FIELD_END(presentation_count), OOA_FIELD_END(reserved),
    OOA_FIELD_END(descriptor_bytes))
OOA_LAYOUT(ooa_iamf_codec_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(id), OOA_FIELD_END(samples_per_frame), OOA_FIELD_END(codec), OOA_FIELD_END(roll_distance),
    OOA_FIELD_END(decoded), OOA_FIELD_END(sample_rate_known), OOA_FIELD_END(sample_rate),
    OOA_FIELD_END(sample_size_known), OOA_FIELD_END(sample_size))
OOA_LAYOUT(ooa_iamf_audio_element_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(id), OOA_FIELD_END(type), OOA_FIELD_END(codec_config_id), OOA_FIELD_END(channels),
    OOA_FIELD_END(layers), OOA_FIELD_END(loudspeaker_layout_known), OOA_FIELD_END(loudspeaker_layout),
    OOA_FIELD_END(substream_count), OOA_FIELD_END(substreams))
OOA_LAYOUT(ooa_iamf_presentation_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(id), OOA_FIELD_END(label_count), OOA_FIELD_END(sub_mix_count), OOA_FIELD_END(labels),
    OOA_FIELD_END(support), OOA_FIELD_END(support_stage), OOA_FIELD_END(support_element_known),
    OOA_FIELD_END(support_element), OOA_FIELD_END(support_message))
OOA_LAYOUT(ooa_iamf_sub_mix_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(element_count), OOA_FIELD_END(layout_count), OOA_FIELD_END(output_mix_gain_parameter_id),
    OOA_FIELD_END(default_output_mix_gain_db))
OOA_LAYOUT(ooa_iamf_mix_element_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(element_id), OOA_FIELD_END(headphones_rendering_mode), OOA_FIELD_END(binaural_filter_profile),
    OOA_FIELD_END(mix_gain_parameter_id), OOA_FIELD_END(default_mix_gain_db), OOA_FIELD_END(annotations),
    OOA_FIELD_END(annotation_count))
OOA_LAYOUT(ooa_iamf_layout_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(layout_type), OOA_FIELD_END(sound_system_known), OOA_FIELD_END(sound_system))
OOA_LAYOUT(ooa_iamf_mp4_input,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(required_flags), OOA_FIELD_END(context),
    OOA_FIELD_END(read_at), OOA_FIELD_END(byte_count), OOA_FIELD_END(max_box_bytes),
    OOA_FIELD_END(max_samples), OOA_FIELD_END(max_depth), OOA_FIELD_END(reserved))
OOA_LAYOUT(ooa_iamf_mp4_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(movie_timescale), OOA_FIELD_END(track_count), OOA_FIELD_END(iamf_track_count),
    OOA_FIELD_END(reserved))
OOA_LAYOUT(ooa_iamf_mp4_track_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(index), OOA_FIELD_END(track_id), OOA_FIELD_END(iamf), OOA_FIELD_END(readable),
    OOA_FIELD_END(status), OOA_FIELD_END(sample_entry_count), OOA_FIELD_END(error_offset),
    OOA_FIELD_END(message), OOA_FIELD_END(handler), OOA_FIELD_END(sample_entries), OOA_FIELD_END(timescale),
    OOA_FIELD_END(fragmented), OOA_FIELD_END(sample_count), OOA_FIELD_END(edit_count), OOA_FIELD_END(roll_known),
    OOA_FIELD_END(roll_distance), OOA_FIELD_END(roll_implied), OOA_FIELD_END(roll_samples),
    OOA_FIELD_END(descriptors), OOA_FIELD_END(descriptor_bytes), OOA_FIELD_END(descriptors_offset))
OOA_LAYOUT(ooa_iamf_mp4_sample_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(size), OOA_FIELD_END(duration), OOA_FIELD_END(offset), OOA_FIELD_END(decode_time),
    OOA_FIELD_END(entry), OOA_FIELD_END(reserved), OOA_FIELD_END(descriptors), OOA_FIELD_END(descriptor_bytes),
    OOA_FIELD_END(descriptors_offset))
OOA_LAYOUT(ooa_iamf_mp4_edit_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(segment_duration), OOA_FIELD_END(media_time))
OOA_LAYOUT(ooa_iamf_mp4_locate_view,
    OOA_FIELD_END(struct_size), OOA_FIELD_END(written_size), OOA_FIELD_END(required_size),
    OOA_FIELD_END(sample), OOA_FIELD_END(preroll_sample), OOA_FIELD_END(preroll_decode_time))
#undef OOA_LAYOUT
#undef OOA_FIELD_END
template<class T> ooa_status input(const T* src, T& value, uint32_t minimum) {
    if (!src) return OOA_INVALID_ARGUMENT;
    uint32_t capacity;
    std::memcpy(&capacity, src, sizeof(capacity));
    if (capacity < minimum) return OOA_ABI_MISMATCH;
    std::memcpy(&value, src, prefix<T>(capacity));
    return OOA_OK;
}
template<class T> ooa_status output(T* dst, T value) {
    if (!dst) return OOA_INVALID_ARGUMENT;
    uint32_t capacity;
    std::memcpy(&capacity, dst, sizeof(capacity));
    if (capacity < 3 * sizeof(uint32_t)) return OOA_ABI_MISMATCH;
    value.struct_size = capacity;
    value.written_size = prefix<T>(capacity);
    value.required_size = sizeof(T);
    std::memcpy(dst, &value, value.written_size);
    return OOA_OK;
}
template<class F> ooa_status guarded(F&& call) noexcept {
    try { return call(); }
    catch (const std::bad_alloc&) { return OOA_OUT_OF_MEMORY; }
    catch (...) { return OOA_DEPENDENCY_ERROR; }
}
#define OOA_END_FIELD(T, f) (offsetof(T, f) + sizeof(T::f))
template<class T> ooa_status validate_native_selection(const T& src, bool native) {
    if (src.native_profile_known > 1) return OOA_INVALID_ARGUMENT;
    if (!src.native_profile_known) return OOA_OK;
    if (src.struct_size < OOA_END_FIELD(T, native_profile)) return OOA_ABI_MISMATCH;
    return native ? OOA_OK : OOA_UNSUPPORTED;
}
} // namespace host
