// SPDX-License-Identifier: Apache-2.0
#include "metadata.hpp"
#include "../iamf/obu.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace cli {
using json::array;
using json::object;
using json::value;
void require(ooa_status status, const char *operation) {
    if (status != OOA_OK)
        throw std::runtime_error(std::string(operation) + " returned " + std::to_string(status));
}

value timestamp(ooa_time t) {
    if (!t.valid) return nullptr;
    return object{{"ticks", t.ticks}, {"num", t.time_base.num}, {"den", t.time_base.den}};
}
template <class T> value known(uint32_t present, T v) {
    return present ? value(v) : value(nullptr);
}
static value payload_location(const ooa_payload_location &location) {
    if (!location.known) return nullptr;
    return object{{"blob_index", location.blob_index},
                  {"word_swapped", bool(location.word_swapped)},
                  {"source_byte_offset", location.source_byte_offset},
                  {"source_bit_offset", location.source_bit_offset},
                  {"bit_count", location.bit_count},
                  {"error_bit", known(location.error_bit_known, location.error_bit)}};
}
value valid_range(ooa_range r) {
    return object{{"begin", known(r.begin_known, r.begin)}, {"end", known(r.end_known, r.end)}};
}
object ear(uint32_t channel) {
    return {{"role", nullptr}, {"name", channel ? "right_ear" : "left_ear"}, {"custom_id", 0}, {"polar", nullptr}};
}
void emit(std::ostream &out, object row) {
    out << json::serialize(row) << '\n';
    if (!out) throw std::runtime_error("metadata write failed");
}
template <class T> static const T &array_entry(ooa_array list, uint32_t index) {
    const auto *data = static_cast<const unsigned char *>(list.data);
    return *reinterpret_cast<const T *>(data + size_t(index) * list.stride);
}
array speaker_list(ooa_array list) {
    array result;
    for (uint32_t i = 0; i < list.count; ++i)
        result.push_back(speaker(array_entry<ooa_speaker>(list, i)));
    return result;
}
array hoa_components(const ooa_element_view &e) {
    const bool gains = e.written_size >= offsetof(ooa_element_view, hoa_component_gains) + sizeof(e.hoa_component_gains)
                       && e.hoa_component_gains;
    array result;
    for (uint32_t i = 0; i < e.hoa_components.count; ++i) {
        const auto &c = array_entry<ooa_hoa_component>(e.hoa_components, i);
        const auto n = static_cast<int>(c.order);
        object row{{"signal_id", e.signal_ids[i]}, {"order", c.order},
                   {"degree", c.degree}, {"acn", n * (n + 1) + c.degree}};
        if (gains) row["gain"] = e.hoa_component_gains[i];
        result.emplace_back(std::move(row));
    }
    return result;
}
value slot(const ooa_slot &s) {
    return object{{"kind", s.kind},
                  {"bed_instance", s.bed_instance},
                  {"bed_role", s.bed_role},
                  {"isf_format", s.isf_format},
                  {"isf_ring", s.isf_ring},
                  {"isf_number", s.isf_number},
                  {"dynamic_ordinal", s.dynamic_ordinal}};
}
object configuration(const ooa_stream_config &c, uint64_t accepted_epoch) {
    array slots;
    for (uint32_t i = 0; i < c.slot_count; ++i)
        slots.push_back(slot(c.slots[i]));
    return {{"type", "configuration"},
            {"slots", std::move(slots)},
            {"id", c.config_id},
            {"epoch", accepted_epoch},
            {"au", c.access_unit},
            {"source_byte", c.source_byte_offset},
            {"start_sample", c.start_sample},
            {"sample_rate", c.sample_rate},
            {"presentation_source_id", c.presentation_source_id},
            {"profile", c.profile},
            {"presentation_id", c.presentation_id},
            {"downmix_config", known(c.downmix_known, c.downmix_config)},
            {"signal_profile", known(c.signal_profile_known, c.signal_profile)},
            {"max_block_samples", c.max_block_samples},
            {"signals", c.signal_count},
            {"elements", c.element_count},
            {"speakers", speaker_list(c.speakers)},
            {"pts", timestamp(c.pts)},
            {"delay_samples", c.delay_samples},
            {"tail_samples", c.tail_samples}};
}
namespace {
value number(double x) {
    if (std::isfinite(x)) return value(x);
    return value(std::isnan(x) ? "nan" : (x < 0 ? "-inf" : "+inf"));
}
array layout_mixes(ooa_array list) {
    array mixes;
    for (uint32_t i = 0; i < list.count; ++i) {
        const auto &mix = array_entry<ooa_layout_mix>(list, i);
        array terms;
        for (uint32_t j = 0; j < mix.terms.count; ++j) {
            const auto &term = array_entry<ooa_mix_term>(mix.terms, j);
            terms.emplace_back(object{{"signal_id", term.signal_id}, {"output", term.output}, {"gain", number(term.gain)}});
        }
        mixes.emplace_back(object{{"begin", mix.begin}, {"end", mix.end}, {"extend", bool(mix.extend)},
                                   {"fallback", bool(mix.fallback)}, {"speakers", speaker_list(mix.speakers)},
                                   {"terms", std::move(terms)}});
    }
    return mixes;
}
object point_controls(const ooa_point_controls &controls) {
    array spreads;
    for (uint32_t i = 0; i < controls.spreads.count; ++i) {
        const auto &s = array_entry<ooa_point_spread>(controls.spreads, i);
        spreads.emplace_back(object{{"begin", s.begin}, {"end", s.end},
                                    {"first", number(s.first)}, {"second", number(s.second)}});
    }
    return {{"snap_angle", number(controls.snap_angle)}, {"arc_cap", bool(controls.arc_cap)},
            {"excluded", speaker_list(controls.excluded)}, {"spreads", std::move(spreads)}};
}
object point_geometry(const ooa_point_geometry &geometry) {
    value screen = nullptr;
    if (geometry.screen_linked)
        screen = object{{"width_azimuth", number(geometry.width_azimuth)}, {"aspect_ratio", number(geometry.aspect_ratio)}};
    array radii;
    for (uint32_t i = 0; i < geometry.radii.count; ++i) {
        const auto &r = array_entry<ooa_point_radius>(geometry.radii, i);
        radii.emplace_back(object{{"begin", r.begin}, {"end", r.end},
                                  {"radius", number(r.radius)}, {"radius_aux", number(r.radius_aux)}});
    }
    return {{"screen", std::move(screen)}, {"radii", std::move(radii)}};
}
value property(ooa_value v) {
    return object{{"origin", v.origin}, {"value", v.present ? number(v.value) : value(nullptr)}};
}
value vec(ooa_vec3 v) {
    return array{v.x, v.y, v.z};
}
value endpoint(ooa_endpoint e) {
    return object{{"position", vec(e.position)}, {"gain", number(e.gain)}};
}
value ints(const int32_t (&v)[3]) {
    return array{v[0], v[1], v[2]};
}
value state(const ooa_oamd_state *p) {
    if (!p) return nullptr;
    const auto &s = *p;
    return object{{"active", bool(s.active)},
                  {"basic_mode", s.basic_mode},
                  {"render_mode", s.render_mode},
                  {"basic_mask", known(s.basic_mask_known, s.basic_mask)},
                  {"render_mask", known(s.render_mask_known, s.render_mask)},
                  {"gain_previous_object", bool(s.gain_previous_object)},
                  {"divergence_reused", bool(s.divergence_reused)},
                  {"gain_db", property(s.gain_db)},
                  {"priority", property(s.priority)},
                  {"divergence", property(s.divergence)},
                  {"divergence_temporal", property(s.divergence_temporal)},
                  {"temporal_candidate_known", bool(s.temporal_candidate_known)},
                  {"snap", property(s.snap)},
                  {"position", s.position_known ? vec(s.position) : value(nullptr)},
                  {"position_origin", s.position_origin},
                  {"differential", bool(s.differential)},
                  {"coarse", ints(s.coarse)},
                  {"distance_factor", property(s.distance_factor)},
                  {"delta", s.delta_known ? ints(s.delta) : value(nullptr)},
                  {"delta_distance", property(s.delta_distance)},
                  {"precision_fifths", s.precision_known ? ints(s.precision_fifths) : value(nullptr)},
                  {"base_coarse", s.base_known ? ints(s.base_coarse) : value(nullptr)},
                  {"base_origin", s.base_origin},
                  {"base_differential", bool(s.base_differential)},
                  {"base_distance", property(s.base_distance)},
                  {"zones", s.zones_known ? value(array{s.horizontal_zone, s.elevation_zone}) : value(nullptr)},
                  {"zones_origin", s.zones_origin},
                  {"size", s.size_known ? vec(s.size) : value(nullptr)},
                  {"size_origin", s.size_origin},
                  {"screen", s.screen_known ? value(object{{"referenced", bool(s.screen_referenced)},
                                                           {"factor", s.screen_factor},
                                                           {"depth_factor", s.depth_factor}})
                                            : value(nullptr)},
                  {"screen_origin", s.screen_origin},
                  {"additional_bit_offset", s.additional_bit_offset},
                  {"additional_bit_count", s.additional_bit_count}};
}
} // namespace
std::string hex_bytes(const uint8_t *bytes, uint64_t count) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string result;
    if (count > result.max_size() / 2) throw std::length_error("metadata byte length exceeds string capacity");
    result.reserve(static_cast<size_t>(count) * 2);
    for (size_t i = 0; i < count; ++i) {
        result += digits[bytes[i] >> 4];
        result += digits[bytes[i] & 15];
    }
    return result;
}
object frame_metadata(const ooa_api_v1 &api, const ooa_frame *frame, const ooa_frame_info &f,
                      std::vector<Plane> &planes) {
    array signals, elements, updates, sources, controls, blobs, gains;
    for (uint32_t i = 0; i < f.signal_count; ++i) {
        auto s = sized<ooa_signal_view>();
        require(api.frame_signal(frame, i, &s), "frame_signal");
        signals.emplace_back(s.signal_id);
        planes.push_back({s.samples, s.sample_stride});
        if (s.sample_count != f.sample_count) throw std::runtime_error("inconsistent PCM plane extent");
    }
    for (uint32_t i = 0; i < f.element_count; ++i) {
        auto e = sized<ooa_element_view>();
        require(api.frame_element(frame, i, &e), "frame_element");
        array ids;
        for (uint32_t j = 0; j < e.signal_count; ++j)
            ids.emplace_back(e.signal_ids[j]);
        elements.push_back(object{{"id", e.element_id},
                                  {"kind", e.kind},
                                  {"signals", std::move(ids)},
                                  {"speakers", speaker_list(e.speakers)},
                                  {"surround_side_pair", bool(e.surround_side_pair)},
                                  {"bed_instance", e.bed_instance},
                                  {"bed_role", e.bed_role},
                                  {"isf_format", e.isf_format},
                                  {"isf_ring", e.isf_ring},
                                  {"isf_number", e.isf_number},
                                  {"dynamic_ordinal", e.dynamic_ordinal},
                                  {"lfe_bypass", bool(e.lfe_bypass)},
                                  {"joc_row", e.joc_row}});
        if (e.kind == OOA_HOA) {
            static constexpr const char *names[] = {"n3d", "sn3d", "fuma"};
            auto &element = elements.back().as_object();
            element["hoa_normalization"] = e.hoa_normalization < std::size(names) ? names[e.hoa_normalization] : "unknown";
            element["hoa_components"] = hoa_components(e);
        }
        if (e.written_size >= offsetof(ooa_element_view, gain_smoothing) + sizeof(e.gain_smoothing) &&
            e.gain_smoothing != 0.0)
            elements.back().as_object()["gain_smoothing"] = e.gain_smoothing;
        if (e.written_size >= offsetof(ooa_element_view, reset_gain_history) + sizeof(e.reset_gain_history) &&
            e.reset_gain_history)
            elements.back().as_object()["reset_gain_history"] = true;
        if (e.written_size >= offsetof(ooa_element_view, layout_mixes) + sizeof(e.layout_mixes) && e.layout_mixes.count)
            elements.back().as_object()["layout_mixes"] = layout_mixes(e.layout_mixes);
        if (e.written_size >= offsetof(ooa_element_view, point_controls) + sizeof(e.point_controls) && e.point_controls)
            elements.back().as_object()["point_controls"] = point_controls(*e.point_controls);
        if (e.written_size >= offsetof(ooa_element_view, point_geometry) + sizeof(e.point_geometry) && e.point_geometry)
            elements.back().as_object()["point_geometry"] = point_geometry(*e.point_geometry);
    }
    for (uint32_t i = 0; i < f.update_count; ++i) {
        auto u = sized<ooa_update_view>();
        require(api.frame_update(frame, i, &u), "frame_update");
        object update{{"element_id", u.element_id},
                      {"kind", u.kind},
                      {"activation", u.activation},
                      {"begin_sample", known(u.absolute_time_known, u.begin_sample)},
                      {"end_sample", known(u.absolute_time_known, u.end_sample)}};
        if (u.kind == OOA_OAMD_NATIVE) {
            update["slot"] = u.slot_known ? slot(u.slot) : value(nullptr);
            update["source_index"] = u.source_index;
            update["native_element_index"] = u.native_element_index;
            update["native_update_index"] = u.native_update_index;
            update["slot_index"] = u.slot_index;
            update["block_offset_factor"] = u.block_offset_factor;
            update["payload_sample_offset"] = u.payload_sample_offset;
            update["ramp_samples"] = u.ramp_samples;
            update["native"] = state(u.native_state);
            update["effective"] = state(u.effective_state);
        } else if (u.kind == OOA_PHYSICAL_LINEAR || u.kind == OOA_ADM_POLAR || u.kind == OOA_ADM_CARTESIAN ||
                   u.kind == OOA_IAMF_MOTION) {
            update["first"] = endpoint(u.first);
            update["last"] = endpoint(u.last);
        }
        updates.emplace_back(std::move(update));
    }
    for (uint32_t i = 0; i < f.blob_count; ++i) {
        auto b = sized<ooa_blob_view>();
        require(api.frame_blob(frame, i, &b), "frame_blob");
        blobs.push_back(object{{"namespace", b.format_namespace},
                               {"version", b.version},
                               {"payload_id", b.payload_id},
                               {"au", b.access_unit},
                               {"source_byte", b.source_byte_offset},
                               {"source_bit", b.source_bit_offset},
                               {"bits", b.bit_count},
                               {"word_swapped", bool(b.word_swapped)},
                               {"hex", hex_bytes(b.bytes, b.byte_count)}});
    }
    for (uint32_t i = 0; i < f.source_count; ++i) {
        auto s = sized<ooa_source_view>();
        require(api.frame_source(frame, i, &s), "frame_source");
        array issues;
        for (uint32_t j = 0; j < s.issue_count; ++j) {
            auto issue = sized<ooa_issue_view>();
            require(api.frame_issue(frame, i, j, &issue), "frame_issue");
            issues.push_back(object{{"issue", issue.issue}, {"payload_bit", issue.payload_bit}});
        }
        sources.push_back(
            object{{"au", s.access_unit},
                   {"source_byte", s.source_byte_offset},
                   {"source_bit", s.source_bit_offset},
                   {"applies_at", known(s.applies_at_known, s.applies_at)},
                   {"coverage_end", known(s.coverage_end_known, s.coverage_end)},
                   {"word_swapped", bool(s.word_swapped)},
                   {"audio_owner", bool(s.audio_owner)},
                   {"intersects_frame", bool(s.intersects_frame)},
                   {"prior_unknown_coverage", bool(s.prior_unknown_coverage)},
                   {"object_count", s.object_count},
                   {"dynamic_count", s.dynamic_count},
                   {"distribute_bed_channels", bool(s.distribute_bed_channels)},
                   {"alternate_ids_present", bool(s.alternate_ids_present)},
                   {"emdf", object{{"sample_offset", known(s.sample_offset_known, s.sample_offset)},
                                   {"duration", known(s.duration_known, s.duration)},
                                   {"group_id", known(s.group_id_known, s.group_id)},
                                   {"codec_data", known(s.codec_data_known, s.codec_data)},
                                   {"discard_unknown", bool(s.discard_unknown)},
                                   {"frame_aligned", known(s.frame_aligned_known, bool(s.frame_aligned))},
                                   {"create_duplicate", bool(s.create_duplicate)},
                                   {"remove_duplicate", bool(s.remove_duplicate)},
                                   {"priority", known(s.priority_known, s.priority)},
                                   {"proc_allowed", known(s.proc_allowed_known, s.proc_allowed)}}},
                   {"content_description", s.content_description},
                   {"dynamic_only", bool(s.dynamic_only)},
                   {"lfe_present", bool(s.lfe_present)},
                   {"isf_format", known(s.isf_format_known, s.isf_format)},
                   {"reserved_bit_offset", s.reserved_bit_offset},
                   {"reserved_bit_count", s.reserved_bit_count},
                   {"hex", hex_bytes(s.payload, s.payload_bytes)},
                   {"issues", std::move(issues)}});
    }
    for (uint32_t i = 0; i < f.control_count; ++i) {
        auto c = sized<ooa_control_view>();
        require(api.frame_control(frame, i, &c), "frame_control");
        array trims, disabled;
        for (uint32_t j = 0; j < c.trim_count; ++j) {
            auto t = c.trim_configs[j];
            trims.push_back(object{{"mode", t.mode},
                                   {"centre_db", property(t.centre_db)},
                                   {"surround_db", property(t.surround_db)},
                                   {"height_db", property(t.height_db)},
                                   {"balance_top_bottom", property(t.balance_top_bottom)},
                                   {"balance_listener", property(t.balance_listener)}});
        }
        for (uint32_t j = 0; j < c.disable_count; ++j)
            disabled.emplace_back(bool(c.disable_for_object[j]));
        controls.push_back(object{{"source_index", c.source_index},
                                  {"native_element_index", c.native_element_index},
                                  {"id", c.id},
                                  {"alternate_id", c.alternate_id},
                                  {"discard_unknown", bool(c.discard_unknown)},
                                  {"body_bit_offset", c.body_bit_offset},
                                  {"body_bit_count", c.body_bit_count},
                                  {"trim_present", bool(c.trim_present)},
                                  {"warp_mode", c.warp_mode},
                                  {"trim_mode", c.trim_mode},
                                  {"trim_reserved", c.trim_reserved},
                                  {"trims", std::move(trims)},
                                  {"disable_for_object", std::move(disabled)}});
    }
    for (uint32_t i = 0; i < f.gain_count; ++i) {
        auto g = sized<ooa_gain_view>();
        require(api.frame_gain(frame, i, &g), "frame_gain");
        gains.push_back(object{{"kind", g.kind},
                               {"applied", bool(g.applied)},
                               {"policy", g.policy},
                               {"linear", g.kind == OOA_GAIN_CLIP && !g.applied ? value(nullptr) : number(g.linear)},
                               {"parameter", known(g.parameter_known, g.parameter)},
                               {"raw_x", g.raw_x},
                               {"raw_y", g.raw_y},
                               {"start_linear", known(g.ramp_known, g.start_linear)},
                               {"begin_sample", known(g.ramp_known, g.begin_sample)},
                               {"end_sample", known(g.ramp_known, g.end_sample)}});
    }
    constexpr auto marker_end = offsetof(ooa_frame_info, eac3_extension_type_a) + sizeof(f.eac3_extension_type_a);
    return {{"type", "frame"},
            {"epoch", f.epoch},
            {"start_sample", f.start_sample},
            {"sample_count", f.sample_count},
            {"sample_rate", f.sample_rate},
            {"codec_valid", valid_range(f.codec_valid)},
            {"profile", f.profile},
            {"intent", f.intent},
            {"presentation_source_id", f.presentation_source_id},
            {"au", known(f.source_known, f.access_unit)},
            {"source_byte", known(f.source_known, f.source_byte_offset)},
            {"pts", timestamp(f.pts)},
            {"dts", timestamp(f.dts)},
            {"source_pts", timestamp(f.source_pts)},
            {"sequence", f.sequence},
            {"config", f.config_id},
            {"presentation_id", f.presentation_id},
            {"eac3_extension_type_a", known(f.source_known && f.written_size >= marker_end, bool(f.eac3_extension_type_a))},
            {"carrier_status", f.carrier_status},
            {"strict_wrapper", bool(f.strict_wrapper)},
            {"carrier_timing", known(f.carrier_timing_known, f.carrier_timing)},
            {"downmix_config", known(f.downmix_known, f.downmix_config)},
            {"signal_profile", f.scene_bound ? value(f.signal_profile) : value(nullptr)},
            {"filter_tail", bool(f.filter_tail)},
            {"delay_samples", f.delay_samples},
            {"tail_samples", f.tail_samples},
            {"base_decoded", bool(f.base_decoded)},
            {"inspect_joc_source", payload_location(f.inspect_joc_source)},
            {"inspect_oamd_source", payload_location(f.inspect_oamd_source)},
            {"joc_error", known(f.joc_error_known, f.joc_error)},
            {"oamd_error", known(f.oamd_error_known, f.oamd_error)},
            {"joc_decoded", bool(f.joc_decoded)},
            {"oamd_decoded", bool(f.oamd_decoded)},
            {"signals_reconstructed", bool(f.signals_reconstructed)},
            {"scene_bound", bool(f.scene_bound)},
            {"signal_ids", std::move(signals)},
            {"elements", std::move(elements)},
            {"updates", std::move(updates)},
            {"blobs", std::move(blobs)},
            {"sources", std::move(sources)},
            {"controls", std::move(controls)},
            {"gains", std::move(gains)}};
}
object diagnostic(const ooa_diagnostic &d) {
    return {{"type", "diagnostic"},
            {"status", d.status},
            {"stage", d.stage},
            {"backend", d.backend_known ? value(object{{"stage", d.backend_stage},
                                                       {"status", d.backend_status},
                                                       {"detail", d.backend_detail}})
                                        : value(nullptr)},
            {"detail", d.detail},
            {"epoch", d.epoch},
            {"byte", known(d.byte_known, d.source_byte_offset)},
            {"bit", known(d.bit_known, d.source_bit_offset)},
            {"au", known(d.au_known, d.access_unit)},
            {"sample", known(d.sample_known, d.sample)},
            {"message", d.message ? d.message : ""},
            {"element", known(d.element_known, d.element_index)},
            {"slot", known(d.slot_known, d.slot_index)},
            {"issue_bit", known(d.issue_known, d.issue_bit)},
            {"native_issue", known(d.issue_known, d.native_issue)},
            {"origin", known(d.origin_known, d.property_origin)}};
}
// A raw IAMF file starts with an IA sequence header OBU (iamf_detail::
// sequence_start, as IamfReader reads it). The file is read only as far as
// that OBU reaches, at most its 2 MB bound. A file that ends while its bytes
// are still a consistent prefix is IAMF: the IAMF path reports the truncation.
bool is_iamf(const std::filesystem::path &path) {
    namespace iamf = ooa::iamf_detail;
    std::ifstream file(path, std::ios::binary);
    std::vector<std::uint8_t> head;
    for (std::size_t want = 64;; want = std::min(want * 2, iamf::obu_max_size)) {
        const auto have = head.size();
        head.resize(want);
        file.read(reinterpret_cast<char *>(head.data() + have), static_cast<std::streamsize>(want - have));
        head.resize(have + static_cast<std::size_t>(file.gcount()));
        const auto start = iamf::sequence_start(head);
        if (start != iamf::SequenceStart::need_more) return start == iamf::SequenceStart::iamf;
        if (head.size() < want) return !head.empty();
        if (want == iamf::obu_max_size) return false;
    }
}
} // namespace cli
