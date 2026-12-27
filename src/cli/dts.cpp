// SPDX-License-Identifier: Apache-2.0
#include "dts.hpp"
#include <ooa/dts_seek.hpp>
#ifdef OOA_CLI_DTS
#include "dts_raw.hpp"
#include "../dts/uhd_fields.hpp"
#include <ooa/dts_uhd_directory.hpp>
#endif
#include <algorithm>
#include <array>
#include <climits>
#include <cstddef>
#include <fstream>
#include <iostream>

namespace cli {
namespace fs = std::filesystem;

bool dts_hd_expanded_sources(const ooa_api_v1 &api) {
    return api.abi_minor >= 15 && supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_HD_EXPANDED_SOURCES);
}

bool dts_exss_mix_resample(const ooa_api_v1 &api) {
    return api.abi_minor >= 49 && supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_CORE);
}

std::optional<ooa::dts::UhdTrackType> raw_dts_uhd(const fs::path &path) {
    using enum ooa::dts::UhdTrackType;
    if (!fs::is_regular_file(path)) return {};
    std::ifstream file(path, std::ios::binary);
    std::array<uint8_t, 4> head;
    if (!file.read(reinterpret_cast<char *>(head.data()), head.size()) ||
        head != std::array<uint8_t, 4>{0x40, 0x41, 0x1b, 0xf2}) {
        if (path.extension() == ".dtsuhd") return objects;
        return {};
    }
#ifdef OOA_CLI_DTS
    // The first sync FTOC declares a full-channel or general mix. Use
    // the same length and CRC checks as the reader before selecting ACE.
    std::array<uint8_t, ooa::dts::max_uhd_ftoc_bytes> prefix;
    std::ranges::copy(head, prefix.begin());
    file.read(reinterpret_cast<char *>(prefix.data() + head.size()), prefix.size() - head.size());
    const auto bytes = std::span(prefix).first(head.size() + file.gcount());
    ooa::BitReader bits(bytes);
    const auto ftoc = ooa::dts::read_ftoc(bytes, bits, {}, false);
    if (ftoc.error.empty() && !ftoc.required && ftoc.mix == ooa::dts::UhdMix::full_channel) return ace;
#endif
    return objects;
}

DtsMovie dts_movie(const fs::path &path, ooa::dts::UhdTrackType type) {
#ifdef OOA_CLI_DTS
    if (!fs::is_regular_file(path)) return {};
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < 8) return {};
    return ooa::dts::read_uhd_mp4(size, [&](uint64_t offset, std::span<uint8_t> bytes) {
        file.seekg(static_cast<std::streamoff>(offset));
        return bool(file.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())));
    }, type);
#else
    (void)type;
    (void)path;
    return {};
#endif
}

namespace {
bool has_uhd_presentations(const ooa_dts_info &dts) {
    return dts.written_size >= offsetof(ooa_dts_info, uhd_waveform_count) + sizeof(dts.uhd_waveform_count);
}

bool has_uhd_representation(const ooa_dts_info &dts) {
    return dts.written_size >= offsetof(ooa_dts_info, uhd_default_representation) + sizeof(dts.uhd_default_representation);
}

bool has_uhd_pbr(const ooa_dts_info &dts) {
    return dts.written_size >= offsetof(ooa_dts_info, uhd_pbr) + sizeof(dts.uhd_pbr) && dts.uhd_pbr.enabled;
}

bool has_mix_xll(const ooa_api_v1 &api, const ooa_dts_info &dts) {
    return api.abi_minor >= 45 && dts.profile == OOA_DTS_EXSS_MIX &&
           dts.written_size >= offsetof(ooa_dts_info, exss_xll) + sizeof(dts.exss_xll);
}

bool has_uhd_channel_mask(const ooa_api_v1 &api, const ooa_dts_info &dts) {
    // On 64-bit hosts this field occupies tail padding in the 1.30 structure.
    return api.abi_minor >= 31 &&
           dts.written_size >= offsetof(ooa_dts_info, uhd_default_channel_mask) + sizeof(dts.uhd_default_channel_mask);
}

void describe_uhd_choices(json::object &row, const ooa::dts::UhdConfig &entry, uint32_t selectable) {
    json::array choices;
    // A single presentation always has ordinal zero, even with a clear wire flag.
    const auto candidates = entry.presentations == 1 ? 1u : selectable;
    for (uint32_t index = 0; index < entry.presentations; ++index) {
        if (!(candidates & (uint32_t{1} << index))) continue;
        json::object choice{{"presentation", choices.size()}, {"index", index}};
        if (const auto &tag = entry.presentation_tags[index])
            choice["id_tag"] = hex_bytes(tag->data(), tag->size());
        choices.push_back(std::move(choice));
    }
    row["dts_uhd_presentations"] = std::move(choices);
}

void describe_uhd_presentations(json::object &row, const ooa_api_v1 &api, const ooa_dts_info &dts,
                                const ooa::dts::UhdConfig *catalogue = nullptr) {
    if (!has_uhd_presentations(dts)) return;
    row["uhd_waveform_count"] = dts.uhd_waveform_count;
    row["uhd_presentation_count"] = dts.uhd_presentation_count;
    row["uhd_selectable_mask"] = dts.uhd_selectable_mask;
    row["uhd_presentation_mask"] = dts.uhd_presentation_mask;
    row["uhd_presentation_index"] = dts.uhd_presentation_index == UINT32_MAX
                                         ? json::value(nullptr) : json::value(dts.uhd_presentation_index);
    const auto mask = has_uhd_channel_mask(api, dts) ? dts.uhd_default_channel_mask : 0u;
    if (has_uhd_representation(dts) && (dts.uhd_default_representation || mask))
        row["uhd_default_representation"] = dts.uhd_default_representation;
    if (mask) row["uhd_default_channel_mask"] = mask;
    if (catalogue) describe_uhd_choices(row, *catalogue, dts.uhd_selectable_mask);
    if (dts.written_size >= offsetof(ooa_dts_info, uhd_studios) + sizeof(dts.uhd_studios)) {
        json::array studios;
        for (uint32_t i = 0; i < dts.uhd_presentation_count; ++i) {
            const auto &studio = dts.uhd_studios[i];
            if (!studio.radius_m) continue;
            studios.emplace_back(json::object{{"presentation_index", i},
                                              {"radius_m", studio.radius_m},
                                              {"horizontal_angle_deg", studio.horizontal_angle_deg},
                                              {"aspect_ratio", studio.aspect_ratio}});
        }
        if (!studios.empty()) row["uhd_studios"] = std::move(studios);
    }
}

struct ProbeFailure : std::runtime_error {
    ProbeFailure(const char *message, ooa_status code) : std::runtime_error(message), status(code) {}
    ooa_status status;
};

#ifdef OOA_CLI_DTS
struct UhdDirectoryOnly : std::runtime_error {
    UhdDirectoryOnly(const char *message, uint32_t mask) : std::runtime_error(message), selectable(mask) {}
    uint32_t selectable;
};

// Reuse the failed probe's first AU. Its FTOC can still identify alternative
// presentations when the default mix needs an explicit scale mapping.
std::optional<uint32_t> probe_uhd_directory(const ooa::dts::UhdConfig &entry, std::span<const uint8_t> bytes) {
    if (entry.presentations < 2) return {};
    const auto result = ooa::DtsUhdDirectoryProbe{}.probe_frame(bytes, true);
    const auto &frame = result.frame;
    if (result.status != ooa::DtsProbeStatus::frame_ready || result.consumed_bytes != bytes.size() ||
        frame.presentations.size() != entry.presentations || frame.clock_rate != entry.clock_rate ||
        frame.sample_rate != entry.sample_rate || frame.frame_duration != entry.frame_ticks)
        return {};
    uint32_t mask = 0;
    for (uint32_t i = 0; i < entry.presentations; ++i)
        if (frame.presentations[i].selectable) mask |= uint32_t{1} << i;
    return mask;
}
#endif
} // namespace

void dts_tracks(const ooa_api_v1 &api, const fs::path &path, const DtsMovie &movie,
                const std::vector<json::object> &other_tracks) {
    const bool has_metadata = other_tracks.size() == movie.all_tracks.size();
    for (const auto &summary : movie.all_tracks) {
        if (!summary.uhd && has_metadata) {
            emit(std::cout, other_tracks[summary.index]);
            continue;
        }
        json::object row{{"type", "track"}, {"stream", summary.index}, {"track_id", summary.track_id},
                         {"media_type", summary.handler == "soun" ? "audio" : summary.handler},
                         {"codec", summary.uhd ? "dts_uhd" : summary.sample_entries.empty() ? "" : summary.sample_entries[0]},
                         {"sample_rate", nullptr}, {"channels", nullptr}, {"codec_supported", false},
                         {"title", nullptr}, {"language", nullptr}, {"default", false}, {"diagnostic", nullptr}};
        if (summary.uhd) {
            row["sample_entry"] = summary.sample_entries.front();
            if (summary.profile) {
                row["sample_rate"] = summary.sample_rate;
                row["waveforms"] = summary.waveforms;
                row["presentations"] = summary.presentations;
                row["decoder_profile"] = summary.profile;
                row["uhd_representation"] = summary.representation;
                if (summary.channel_mask) row["uhd_channel_mask"] = summary.channel_mask;
            }
            if (has_metadata) {
                const auto &metadata = other_tracks[summary.index];
                for (const auto *field : {"title", "language", "default"}) row[field] = metadata.at(field);
            }
            const auto it = std::ranges::find(movie.tracks, summary.index, &DtsTrack::index);
            if (it != movie.tracks.end()) {
                row["time_base"] = json::array{1, it->timescale};
                row["samples"] = it->samples.size();
                row["fragmented"] = it->fragmented;
                const bool ace = it->full_channel;
                const bool available = ace ? api.abi_minor >= 81 && supports(api, OOA_CAP_DTS_DECODE, OOA_DTS_NATIVE_ACE)
                                           : supports(api, OOA_CAP_DTS_UHD_OBJECTS);
                if (ace && !available)
                    row["diagnostic"] = json::object{{"status", "unsupported"}, {"message", "ACE MP4 requires ABI 1.81 and native ACE"}};
                if (available) {
                    auto probe_offset = it->samples.front().offset;
                    const auto diagnostic = [&](const std::runtime_error &error) {
                        row["diagnostic"] = json::object{{"byte", probe_offset}, {"message", error.what()}};
                    };
                    try {
                        row["edited_samples"] = dts_timeline(*it, movie.movie_timescale).frames;
                        DtsOptions options;
                        if (ace) options.ace.emplace();
                        const auto probe = read_dts_scene(api, path, 1, &*it, options, {}, nullptr, &probe_offset);
                        if (ace) {
                            row["decoder"] = "native_ace_v1";
                            row["channels"] = probe.channels;
                            row["scene_bound"] = probe.bound;
                        } else describe_uhd_presentations(row, api, probe.dts, &it->entries.front());
                        row["codec_supported"] = true;
                        row["probe"] = probe.delayed ? "first_lossless_access_unit" : "first_access_unit";
#ifdef OOA_CLI_DTS
                    } catch (const UhdDirectoryOnly &error) {
                        diagnostic(error);
                        row["probe"] = "first_access_unit_directory";
                        row["uhd_presentation_count"] = summary.presentations;
                        row["uhd_selectable_mask"] = error.selectable;
                        describe_uhd_choices(row, it->entries.front(), error.selectable);
#endif
                    } catch (const ProbeFailure &error) {
                        diagnostic(error);
                        if (ace) row["diagnostic"].as_object()["status"] =
                            error.status == OOA_UNSUPPORTED ? "unsupported" : "invalid_data";
                    } catch (const std::runtime_error &error) {
                        diagnostic(error);
                        if (ace) row["diagnostic"].as_object()["status"] = "invalid_data";
                    }
                }
            } else {
                row["diagnostic"] = json::object{
                    {"status", summary.status == ooa::dts::Mp4Result::Status::unsupported ? "unsupported" : "invalid_data"},
                    {"byte", summary.error_offset}, {"message", summary.message}};
            }
        }
        emit(std::cout, std::move(row));
    }
}

const DtsTrack &dts_track(const DtsMovie &movie, std::optional<unsigned> stream) {
    if (!stream && movie.tracks.size() == 1) return movie.tracks.front();
    if (!stream && movie.tracks.size() > 1) throw std::runtime_error("select a DTS-UHD track with --stream");
    if (stream) {
        const auto it = std::ranges::find(movie.tracks, *stream, &DtsTrack::index);
        if (it != movie.tracks.end()) return *it;
    }
    for (const auto &t : movie.all_tracks)
        if (t.uhd && (!stream || *stream == t.index))
            throw std::runtime_error(t.message + " at byte " + std::to_string(t.error_offset));
    throw std::runtime_error("no DTS-UHD track at the requested stream index");
}

ooa::mp4::PcmTimeline dts_timeline(const DtsTrack &track, uint32_t movie_clock) {
    const auto &config = track.entries.front();
    const auto count = config.frame_ticks * (config.sample_rate / config.clock_rate);
    return {track, movie_clock, config.sample_rate, static_cast<int64_t>(track.samples.size()) * count};
}

namespace {
const char *scale_name(uint32_t mode) {
    switch (mode) {
    case OOA_DTS_UHD_SCALE_TABLE_25: return "table-25";
    case OOA_DTS_UHD_SCALE_TEXT_19: return "text-19";
    default: throw std::runtime_error("unknown DTS-UHD presentation scale mapping");
    }
}
} // namespace

json::object dts_input(const DtsTrack *track, const DtsOptions &options, uint32_t sample_rate,
                       const DtsHdInput *hd) {
    json::object row{{"type", "input"}, {"codec", options.hd ? options.hd->codec : "dts_uhd"},
                     {"stream", track ? track->index : 0},
                     {"byte_coordinates", "file"}, {"sample_rate", sample_rate},
                     {"time_base", json::array{1, track ? track->timescale : sample_rate}},
                     {"export_extent", track && !track->edits.empty() ? "movie_edits" : "decoded_samples"}};
    if (options.hd_file) {
        const auto &file = options.file_presentation();
        row["format"] = "dtshd";
        row["data_offset"] = options.hd_file->offset;
        if (options.hd_file->count > 1) row["presentation_count"] = options.hd_file->count;
        row["container_sample_rate"] = file.rate;
        row["encoder_delay"] = file.delay;
        row["original_samples"] = file.samples;
        row["export_extent"] = "original_samples";
    }
    if (hd) {
        const auto &media = hd->container();
        const auto [num, den] = media.time_base();
        row["stream"] = media.stream_index();
        row["format"] = media.matroska() ? "matroska" : "mov";
        row["byte_coordinates"] = media.matroska() ? "elementary" : "file";
        row["time_base"] = json::array{num, den};
        row["export_extent"] = media.has_dts_placements() ? "movie_edits" : "container_packet_intersections";
        if (options.exss_presentation) row["container_sample_rate"] = media.container_sample_rate();
    }
    if (options.ace) {
        row["decoder"] = "native_ace_v1";
        row["ace_spectral_profile"] = options.ace_spectral_profile ? "envelope_v1" : "default";
        row["ace_prediction"] = options.ace->prediction == OOA_DTS_ACE_UNARY21 ? "unary21" : "uniform11";
        if (track) row["uhd_channel_mask"] = track->entries.front().channel_mask;
    }
    if (options.xll_start.units) {
        row["xll_preroll_aus"] = options.xll_start.units;
        row["xll_preroll_samples"] = options.xll_start.samples;
    }
    if (options.exss_presentation || options.hd_file)
        row["presentation"] = options.exss_presentation.value_or(0);
    if (options.lbr_lfe_bits) row["lbr_lfe_bits_override"] = options.lbr_lfe_bits;
    if (options.uhd_presentation) row["dts_uhd_presentation"] = *options.uhd_presentation;
    if (options.panner) row["dts_panner"] = options.panner->name;
    if (options.playback_enabled()) {
        const auto &p = options.playback;
        row["dts_playback"] = json::object{{"profile", "ooa_dts_uhd_v1"},
                                            {"target_loudness", p.target_known ? json::value(p.target_loudness) : nullptr},
                                            {"drc", dts_drc_names.at(p.drc)}};
    }
    if (!options.ranges_file.empty()) row["export_extent"] = "ranges";
    if (!options.branch_path.empty()) row["export_extent"] = "branch_path";
    if (!options.object_ids.empty()) row["dts_object_ids"] = json::value_from(options.object_ids);
    if (!options.adjustments.empty()) {
        json::array adjustments;
        for (const auto &a : options.adjustments)
            adjustments.push_back({{"object_id", a.object_id}, {"gain_db", a.gain_db},
                                   {"azimuth_delta", a.azimuth_delta}, {"elevation_delta", a.elevation_delta}});
        row["dts_adjustments"] = std::move(adjustments);
    }
    if (options.source_index)
        row["dts_source_index"] = options.source_index == OOA_DTS_UHD_INDEX_LAST ? "last-index" : "count";
    if (options.new_points)
        row["dts_new_points"] = options.new_points == OOA_DTS_UHD_NEW_POINT_DEFAULTS ? "object-defaults" : "point-start";
    if (options.screen_mode == OOA_ADM_SCREEN_NONE) row["dts_screen"] = nullptr;
    if (options.screen_mode == OOA_ADM_SCREEN_GIVEN) {
        const auto &s = options.screen;
        row["dts_screen"] = json::object{{"width_azimuth", s.width_azimuth}, {"aspect_ratio", s.aspect_ratio},
                                         {"azimuth", s.azimuth}, {"elevation", s.elevation}};
    }
    if (options.bed_order) row["dts_bed_order"] = "mask";
    if (options.scale) row["dts_scale"] = scale_name(options.scale);
    if (track) {
        row["format"] = "dts-uhd-mp4";
        row["track_id"] = track->track_id;
        row["decoder_profile"] = track->entries.front().profile;
        row["fragmented"] = track->fragmented;
    }
    return row;
}

json::object dts_playback_report(const ooa_render_result &result) {
    const auto &p = result.dts_playback;
    if (result.written_size < offsetof(ooa_render_result, dts_playback) + sizeof(p) || !p.active)
        throw std::runtime_error("missing DTS-UHD playback report");
    static constexpr std::array statuses{"disabled", "missing", "pending", "default", "none", "preset", "applied"};
    return {{"presentation_index", p.presentation_index}, {"drc", dts_drc_names.at(p.drc)},
            {"drc_status", statuses.at(p.drc_status)},
            {"measured_loudness", p.loudness_known ? json::value(p.measured_loudness) : nullptr},
            {"normalization_db", p.normalization_db}, {"drc_min_db", p.drc_min_db}, {"drc_max_db", p.drc_max_db},
            {"curve_index", p.drc_status >= OOA_DTS_DRC_NONE ? json::value(p.curve_index) : nullptr},
            {"custom_smoothing", p.drc_status == OOA_DTS_DRC_APPLIED ? json::value(bool(p.custom_smoothing)) : nullptr}};
}

namespace {
json::array object_ids(std::span<const uint32_t> words) {
    json::array ids;
    for (size_t id = 0; id < words.size() * 32; ++id)
        if (words[id / 32] & (uint32_t{1} << (id % 32))) ids.emplace_back(id);
    return ids;
}

template <class T> json::array uhd_rows(const ooa_array &rows, json::object (*describe)(const T &)) {
    json::array result;
    const auto *data = static_cast<const unsigned char *>(rows.data);
    for (uint32_t i = 0; i < rows.count; ++i)
        result.push_back(describe(*reinterpret_cast<const T *>(data + size_t(i) * rows.stride)));
    return result;
}

json::object uhd_object(const ooa_dts_uhd_object &o) {
    json::object entry{{"object_id", o.object_id}, {"presentation_index", o.presentation_index},
                       {"object_type", o.object_type}, {"importance", o.importance},
                       {"loudness", nullptr}, {"interaction", nullptr}};
    if (o.loudness_present)
        entry["loudness"] = json::object{{"code", o.loudness_code}, {"integrated_loudness", o.integrated_loudness},
                                         {"match_replaced", bool(o.match_replaced)}, {"match_similar", bool(o.match_similar)}};
    if (o.interactive)
        entry["interaction"] = json::object{{"limits_present", bool(o.limits_present)},
                                            {"max_boost_db", o.max_boost_db}, {"max_attenuation_db", o.max_attenuation_db},
                                            {"max_azimuth_delta", o.max_azimuth_delta},
                                            {"max_elevation_delta", o.max_elevation_delta}};
    return entry;
}

json::object uhd_profile(const ooa_dts_uhd_drc_profile &p) {
    json::object entry{{"curve_index", nullptr}, {"curve_code", nullptr}, {"curve_parameters", nullptr},
                       {"smoothing_codes", nullptr}, {"smoothing_parameters", nullptr}};
    if (p.curve_present) {
        entry["curve_index"] = p.curve_index;
        if (p.curve_index == 15) {
            entry["curve_code"] = p.curve_code;
            entry["curve_parameters"] = json::value_from(std::span(p.curve_parameters));
        }
    }
    if (p.smoothing_present) {
        entry["smoothing_codes"] = json::value_from(std::span(p.smoothing_codes));
        entry["smoothing_parameters"] = json::value_from(std::span(p.smoothing_parameters));
    }
    return entry;
}

json::object uhd_static_metadata(const ooa_dts_uhd_static_metadata &s) {
    json::array measurements, profiles;
    for (const auto &m : std::span(s.measurements).first(s.available_measurements))
        measurements.push_back({{"loudness_code", m.loudness_code}, {"asset_type", m.asset_type},
                                {"measurement_type", m.measurement_type}, {"integrated_loudness", m.integrated_loudness}});
    if (s.complete)
        for (const auto &profile : s.profiles) profiles.push_back(uhd_profile(profile));
    return {{"presentation_index", s.presentation_index}, {"packet_count", s.packet_count},
            {"packet_bytes", s.packet_bytes}, {"packets_received", s.packets_received},
            {"update", bool(s.update)}, {"reused", bool(s.reused)}, {"complete", bool(s.complete)},
            {"nominal", bool(s.nominal)}, {"measurement_count", s.measurement_count},
            {"offline", s.offline_present ? json::value(bool(s.offline)) : nullptr},
            {"measurements", std::move(measurements)}, {"profiles", std::move(profiles)}};
}

json::object presentation_scale(const ooa_dts_info &dts, const ooa_frame_info &info) {
    const auto &outputs = info.output_gains;
    if (info.written_size < offsetof(ooa_frame_info, output_gains) + sizeof(outputs) ||
        outputs.count != std::size(dts.uhd_scale_codes))
        throw std::runtime_error("incomplete DTS-UHD presentation gains");
    // Both arrays use 2, 5, 7 and 11 full-band channels in that order.
    // Preserve omitted codes alongside their gains resolved by the decoder.
    json::array codes, gains;
    const auto *data = static_cast<const unsigned char *>(outputs.data);
    for (uint32_t i = 0; i < outputs.count; ++i) {
        const auto *entry = reinterpret_cast<const ooa_output_gain *>(data + size_t(i) * outputs.stride);
        codes.push_back(dts.uhd_scale_mask & (1u << i) ? json::value(dts.uhd_scale_codes[i]) : nullptr);
        gains.emplace_back(entry->gain);
    }
    return {{"mode", scale_name(dts.uhd_scale_mode)}, {"codes", std::move(codes)}, {"gains", std::move(gains)}};
}

json::object scene_frame(const ooa_api_v1 &api, const ooa_frame *frame, const ooa_frame_info &info,
                         const ooa_dts_info &dts, bool report_xll) {
    std::vector<Plane> planes;
    auto scene = frame_metadata(api, frame, info, planes);
    // Keep the scene bindings without the native OAMD slots and JOC rows.
    json::array elements;
    for (auto &item : scene.at("elements").as_array()) {
        auto &e = item.as_object();
        json::object element{{"id", e.at("id")}, {"kind", e.at("kind")}, {"signals", std::move(e.at("signals"))}};
        if (e.at("kind").to_number<uint32_t>() == OOA_DIRECT_SPEAKERS) {
            element["speakers"] = std::move(e.at("speakers"));
            element["surround_side_pair"] = e.at("surround_side_pair");
        }
        for (const auto *key : {"gain_smoothing", "reset_gain_history", "hoa_normalization", "hoa_components",
                                "layout_mixes", "point_controls", "point_geometry"})
            if (auto *field = e.if_contains(key)) element[key] = std::move(*field);
        elements.push_back(std::move(element));
    }
    json::object row{{"type", "frame"},
                     {"epoch", info.epoch},
                     {"au", info.access_unit},
                     {"source_byte", info.source_byte_offset},
                     {"access_unit_bytes", dts.access_unit_bytes},
                     {"dts_profile", dts.profile},
                     {"profile", info.profile},
                     {"start_sample", info.start_sample},
                     {"sample_count", info.sample_count},
                     {"sample_rate", info.sample_rate},
                     {"scene_bound", bool(info.scene_bound)},
                     {"signal_ids", std::move(scene.at("signal_ids"))},
                     {"elements", std::move(elements)},
                     {"updates", std::move(scene.at("updates"))}};
    if (dts.written_size >= offsetof(ooa_dts_info, uhd_clock) + sizeof(dts.uhd_clock) && dts.uhd_clock.rate_hz) {
        const auto &clock = dts.uhd_clock;
        json::object timing{{"rate_hz", clock.rate_hz}, {"duration_ticks", clock.duration_ticks},
                            {"sync_frame", bool(clock.sync_frame)}};
        if (clock.time_code_present)
            timing["time_code"] = (uint64_t{clock.time_code_hi} << 32) | clock.time_code_lo;
        row["uhd_clock"] = std::move(timing);
    }
    if (dts.profile == OOA_DTS_UHD_ACE) {
        auto ace = sized<ooa_dts_ace_info>();
        require(api.dts_ace_frame_info(frame, &ace), "dts_ace_frame_info");
        constexpr std::array bindings{"unique", "partial", "external"};
        row["ace_binding"] = bindings.at(ace.binding);
        row["ace_lookahead_samples"] = ace.lookahead_samples;
        row["sync"] = bool(ace.sync_frame);
        json::array coded, declared;
        for (uint32_t i = 0; i < ace.channel_count; ++i) {
            declared.push_back(speaker(ace.declared[i]));
            coded.push_back(ace.coded_known_mask & (1u << i) ? json::value(speaker_name(ace.coded_roles[i]))
                                                            : json::value(nullptr));
        }
        row["ace_coded_roles"] = std::move(coded);
        row["ace_declared_speakers"] = std::move(declared);
        if (dts.written_size >= offsetof(ooa_dts_info, uhd_static_metadata) + sizeof(dts.uhd_static_metadata))
            row["uhd_static_metadata"] = uhd_rows(dts.uhd_static_metadata, uhd_static_metadata);
        if (api.abi_minor >= 66)
            row["ace_object_gain"] = info.output_gains.count
                ? static_cast<const ooa_output_gain *>(info.output_gains.data)->gain : 1.;
        return row;
    }
    if (dts.profile == OOA_DTS_UHD_XLL) {
        describe_uhd_presentations(row, api, dts);
        if (has_uhd_pbr(dts)) {
            const auto &p = dts.uhd_pbr;
            row["base_decoded"] = bool(info.base_decoded);
            row["uhd_pbr"] = json::object{
                {"sync_present", bool(p.sync_present)},
                {"sync_offset_bytes", p.sync_present ? json::value(p.sync_offset_bytes) : nullptr},
                {"initial_delay_frames", p.sync_present ? json::value(p.initial_delay_frames) : nullptr},
                {"buffer_bytes", p.buffer_bytes ? json::value(p.buffer_bytes) : nullptr},
                {"payload_bytes", p.payload_bytes}, {"buffered_bytes", p.buffered_bytes}, {"muted", bool(p.muted)}};
        }
        if (dts.written_size >= offsetof(ooa_dts_info, uhd_objects) + sizeof(dts.uhd_objects))
            row["uhd_objects"] = uhd_rows(dts.uhd_objects, uhd_object);
        if (dts.written_size >= offsetof(ooa_dts_info, uhd_static_metadata) + sizeof(dts.uhd_static_metadata))
            row["uhd_static_metadata"] = uhd_rows(dts.uhd_static_metadata, uhd_static_metadata);
    } else {
        if (const auto aus = dts_group_aus(api, dts)) row["exss_core_aus"] = aus;
        if (const auto lookahead = dts_mix_lookahead(api, dts)) row["exss_mix_lookahead_samples"] = *lookahead;
        if (dts.written_size >= offsetof(ooa_dts_info, exss) + sizeof(dts.exss) && dts.exss.present) {
            row["exss_presentation"] = dts.exss.presentation;
            row["exss_asset"] = dts.exss.asset;
            if (api.abi_minor >= 43 && dts.profile == OOA_DTS_EXSS_MIX &&
                dts.written_size >= offsetof(ooa_dts_info, exss_asset_mask) + sizeof(dts.exss_asset_mask))
                row["exss_asset_mask"] = dts.exss_asset_mask;
            if (api.abi_minor >= 44 && dts.profile == OOA_DTS_EXSS_MIX &&
                dts.written_size >= offsetof(ooa_dts_info, exss_drc) + sizeof(dts.exss_drc)) {
                const auto &drc = dts.exss_drc;
                row["exss_drc"] = json::object{{"requested_percent", drc.requested_percent},
                                               {"asset_mask", drc.asset_mask}, {"rev2_mask", drc.rev2_mask},
                                               {"custom_mask", drc.custom_mask}};
            }
            if (has_mix_xll(api, dts)) {
                const auto &xll = dts.exss_xll;
                row["exss_xll"] = json::object{{"asset_mask", xll.asset_mask}, {"core_mask", xll.core_mask},
                                               {"muted_mask", xll.muted_mask}, {"fade_in_mask", xll.fade_in_mask}};
            }
        }
        row["standard_heights"] = bool(dts.standard_heights);
        row["compatibility_fallback"] = bool(dts.compatibility_fallback);
        if (dts.written_size >= offsetof(ooa_dts_info, core_padding_samples) + sizeof(dts.core_padding_samples) &&
            dts.core_padding_samples)
            row["core_padding_samples"] = dts.core_padding_samples;
        if (dts.written_size >= offsetof(ooa_dts_info, hd_fold) + sizeof(dts.hd_fold)) {
            switch (dts.hd_fold) {
            case OOA_DTS_FOLD_EXPLICIT: row["hd_fold"] = "explicit"; break;
            case OOA_DTS_FOLD_POSITION: row["hd_fold"] = "position"; break;
            case OOA_DTS_FOLD_COMPONENTS: row["hd_fold"] = "components"; break;
            case OOA_DTS_FOLD_MIXED: row["hd_fold"] = "mixed"; break;
            }
        }
        if (dts.written_size >= offsetof(ooa_dts_info, hd_au_flags) + sizeof(dts.hd_au_flags)) {
            // These flags describe HD object frames. A channel-only
            // presentation does not report which XLL channels use Core.
            if (dts.hd_declarations || dts.profile != OOA_DTS_HD_MA) {
                row["hd_static_fields"] = bool(dts.hd_au_flags & OOA_DTS_HD_STATIC_FIELDS);
                row["hd_core_residual"] = bool(dts.hd_au_flags & OOA_DTS_HD_CORE_RESIDUAL);
            }
            if (report_xll || has_mix_xll(api, dts)) {
                row["base_decoded"] = bool(info.base_decoded);
                row["xll_muted"] = bool(dts.hd_au_flags & OOA_DTS_HD_XLL_MUTED);
                row["xll_fade_in"] = bool(dts.hd_au_flags & OOA_DTS_HD_XLL_FADE_IN);
            }
        }
        if (dts.written_size >= offsetof(ooa_dts_info, hd_position_mask) + sizeof(dts.hd_position_mask)) {
            row["hd_declarations"] = dts.hd_declarations;
            row["hd_position_ids"] = object_ids({&dts.hd_position_mask, 1});
        }
    }
    if (dts.written_size >= offsetof(ooa_dts_info, active_ids) + sizeof(dts.active_ids)) {
        row["dts_available_ids"] = object_ids(dts.available_ids);
        row["dts_active_ids"] = object_ids(dts.active_ids);
    }
    if (dts.written_size >= offsetof(ooa_dts_info, uhd_scale_codes) + sizeof(dts.uhd_scale_codes) &&
        dts.uhd_scale_mode)
        row["presentation_scale"] = presentation_scale(dts, info);
    return row;
}
} // namespace

std::span<const uint8_t> read_dts_sample(std::istream &file, const DtsTrack &track, size_t packet,
                                         std::span<uint8_t> buffer) {
    const auto &sample = track.samples[packet];
    if (!packet || sample.offset != track.samples[packet - 1].offset + track.samples[packet - 1].size)
        file.seekg(static_cast<std::streamoff>(sample.offset));
    if (!file.read(reinterpret_cast<char *>(buffer.data()), sample.size))
        throw std::runtime_error("short DTS-UHD MP4 sample");
    const bool sync = buffer[0] == 0x40 && buffer[1] == 0x41 && buffer[2] == 0x1b && buffer[3] == 0xf2;
    if (sample.sync != sync)
        throw std::runtime_error("DTS-UHD sync flag mismatch at byte " + std::to_string(sample.offset));
    return buffer.first(sample.size);
}

static bool matches_xll(const ooa_api_v1 &api, const ooa::dts::UhdConfig &entry,
                        const ooa_frame_info &frame, const ooa_dts_info &dts) {
    // Annex B.2.2 counts all XLL waveforms, including nonselectable
    // presentations. Derived bed and AmbiX planes belong only to the scene.
    // Before ABI 1.28 the single supported presentation exposed every waveform.
    const bool directory = has_uhd_presentations(dts);
    const auto presentations = directory ? dts.uhd_presentation_count : 1u;
    const auto waveforms = directory ? dts.uhd_waveform_count : frame.signal_count;
    const bool has_mask = has_uhd_channel_mask(api, dts);
    const bool matches = has_uhd_representation(dts)
                             ? (has_mask || entry.representation != 0) &&
                                   ooa::dts::matches_uhd_representation(entry, dts.uhd_default_representation,
                                                                       has_mask ? dts.uhd_default_channel_mask : 0u)
                             : entry.representation == 6;
    // The physical sample and clock are known throughout PBR acquisition.
    // Only a decoded XLL frame can confirm the waveform count.
    const bool waiting = has_uhd_pbr(dts) && dts.uhd_pbr.muted;
    return matches && presentations == entry.presentations && (waiting || waveforms == entry.waveforms);
}

void check_dts_sample(const ooa_api_v1 &api, const DtsTrack &track,
                      const ooa_frame_info &frame, const ooa_dts_info &dts) {
    const auto &entry = track.entries.front();
    const auto &sample = track.samples.at(frame.access_unit);
    const auto count = entry.frame_ticks * (entry.sample_rate / entry.clock_rate);
    // ACE has one presentation. The reader verifies the exact Table B-5
    // mask on every sync AU, including layouts with ambiguous headers.
    const bool matches = track.full_channel ? dts.profile == OOA_DTS_UHD_ACE && frame.signal_count == entry.waveforms
                                             : matches_xll(api, entry, frame, dts);
    if (!matches || frame.sample_rate != entry.sample_rate || dts.access_unit_bytes != sample.size ||
        frame.sample_count != count || frame.start_sample != static_cast<int64_t>(frame.access_unit) * count)
        throw std::runtime_error("DTS-UHD access unit disagrees with udts at byte " + std::to_string(sample.offset));
}

ooa_dts_config dts_reader_config(const ooa_api_v1 &api, const DtsOptions &options, const DtsTrack *track) {
    auto config = sized<ooa_dts_config>();
    if (options.hd) {
        if (options.mix_drc_percent && api.abi_minor < 44)
            throw std::runtime_error("--dts-mix-drc requires libooa ABI 1.44");
        const bool resample = options.hd->kind == DtsHdKind::mix && dts_exss_mix_resample(api);
        config = options.hd_reader(options.hd->presentation, resample);
        if (options.lbr_lfe_bits) {
            if (api.abi_minor < 128) throw std::runtime_error("--lbr-lfe-bits requires libooa ABI 1.128");
            config.required_flags |= options.lbr_lfe_bits == 16 ? OOA_DTS_EXPRESS_LFE16 : OOA_DTS_EXPRESS_LFE24;
        }
        if (config.presentation == OOA_DTS_HD_OBJECTS_V1 && dts_hd_expanded_sources(api))
            config.required_flags |= OOA_DTS_HD_EXPANDED_SOURCES;
    } else if (options.ace) {
        config.presentation = OOA_DTS_NATIVE_ACE_V1;
        config.ace = *options.ace;
        config.required_flags = options.bed_order | options.ace_spectral_profile;
        if (track) {
            config.required_flags |= OOA_DTS_ACE_CHANNEL_MASK;
            config.ace_channel_mask = track->entries.front().channel_mask;
        }
    } else {
        config = ooa::dts_uhd_config(options.object_ids, options.source_index, options.scale,
                                     options.uhd_presentation, options.new_points, options.bed_order, options.adjustments);
    }
    return config;
}

DtsTrackProbe read_dts_scene(const ooa_api_v1 &api, const fs::path &path, uint64_t epoch, const DtsTrack *track,
                    const DtsOptions &options,
                    const std::function<void(const ooa_frame *, const ooa_frame_info &, json::object)> &consume,
                    DtsHdInput *hd, uint64_t *probe_offset) {
    std::ifstream file;
    if (!hd) file.open(path, std::ios::binary);
    if (!hd && !file) throw std::runtime_error("cannot open DTS input: " + path.string());
    auto config = dts_reader_config(api, options, track);
    const bool standalone_xll = config.presentation == OOA_DTS_NATIVE_XLL_V1;
    config.epoch = epoch;
    const auto &start = options.xll_start;
    if (!track && !hd && !options.hd_file && !start.units) config.input_mode = OOA_BYTE_STREAM;
#ifdef OOA_CLI_DTS
    std::optional<DtsRawInput> split;
    if (!hd && (start.units || options.hd_file)) split.emplace(file, options.hd_file);
#endif
    ooa_dts_reader *handle{};
    require(api.dts_create(&config, &handle), "dts_create");
    std::unique_ptr<ooa_dts_reader, decltype(api.dts_destroy)> reader(handle, api.dts_destroy);
    std::vector<uint8_t> buffer(track ? track->entries.front().max_payload : config.input_mode == OOA_BYTE_STREAM ? 32768 : 0);
    size_t packet = 0;
    uint64_t elementary = options.hd_file ? options.hd_file->offset : 0, source_end = 0;
    uint64_t primed = 0;
    std::optional<uint64_t> first_lossless;
    uint32_t decoded_xll{};
    std::span<const uint8_t> remaining;
    for (;;) {
        // Probing ACE drains just the first AU, so a malformed second
        // packet cannot change the result of first-sample discovery.
        const bool probe_drain = options.ace && !consume && packet == 1;
        const auto *sample = track && !probe_drain && packet < track->samples.size() ? &track->samples[packet] : nullptr;
        if (probe_offset && !probe_drain) *probe_offset = sample ? sample->offset : source_end;
        if (hd) {
            // The catalogue already selected the first AU. Later AUs can
            // complete the delayed XLL frame, even within the same packet.
            remaining = !consume && elementary == 0 ? hd->retry() : hd->next();
        } else if (sample) {
            remaining = read_dts_sample(file, *track, packet, buffer);
#ifdef OOA_CLI_DTS
        } else if (split) {
            remaining = split->next().unit;
#endif
        } else if (!track && remaining.empty() && !file.eof()) {
            file.read(reinterpret_cast<char *>(buffer.data()), buffer.size());
            if (file.bad() || (file.fail() && !file.eof())) throw std::runtime_error("DTS input read failed");
            remaining = std::span(buffer).first(static_cast<size_t>(file.gcount()));
        }
        if (primed < start.units) {
            const auto offset = hd ? hd->source_offset() : elementary;
            const auto status = api.dts_preroll(handle, remaining.data(), static_cast<uint32_t>(remaining.size()));
            if (status != OOA_OK) {
                auto d = sized<ooa_diagnostic>();
                api.dts_diagnostic(handle, &d);
                throw std::runtime_error(std::string(d.message ? d.message : "DTS preroll failed") +
                                         " in preroll AU " + std::to_string(primed) + " at byte " + std::to_string(offset));
            }
            elementary += remaining.size();
            ++primed;
            continue;
        }
        ooa_frame *raw{};
        uint32_t used{};
        const bool finish = remaining.empty();
        if (hd && !finish) hd->queue_current();
        const auto status = finish ? api.dts_finish(handle, &raw)
                                   : api.dts_push(handle, remaining.data(), static_cast<uint32_t>(remaining.size()),
                                                  &used, &raw);
        if (status == OOA_END) {
            if (!consume && elementary) throw std::runtime_error("DTS track ended before the first lossless XLL frame");
            if (!consume) throw std::runtime_error("DTS track has no audio frames");
            return {};
        }
        if (status != OOA_OK && status != OOA_NEED_INPUT) {
            auto d = sized<ooa_diagnostic>();
            if (api.dts_diagnostic(handle, &d) == OOA_OK) {
                if (d.au_known) d.access_unit += primed;
                if (d.byte_known && (track || hd)) {
                    if (hd && d.source_byte_offset < elementary + remaining.size()) {
                        if (const auto source = hd->map_byte(d.source_byte_offset)) d.source_byte_offset = *source;
                        else d.byte_known = 0;
                    } else if (finish) {
                        if (d.source_byte_offset == elementary) d.source_byte_offset = source_end;
                        else d.byte_known = 0;
                    } else {
                        d.source_byte_offset = (sample ? sample->offset : hd->source_offset()) +
                                               (d.source_byte_offset - elementary);
                    }
                }
                if (!consume && d.message) {
#ifdef OOA_CLI_DTS
                    if (sample && packet == 0) {
                        if (auto mask = probe_uhd_directory(track->entries.front(), remaining))
                            throw UhdDirectoryOnly(d.message, *mask);
                    }
#endif
                    if (probe_offset && d.byte_known) *probe_offset = d.source_byte_offset;
                    throw ProbeFailure(d.message, status);
                }
                auto row = diagnostic(d);
                row["operation"] = finish ? "dts_finish" : "dts_push";
                emit(std::cerr, std::move(row));
            }
            require(status, options.hd ? options.hd->name : "DTS-UHD");
        }
        remaining = remaining.subspan(used);
        elementary += used;
        if (!finish && (sample || hd)) source_end = (sample ? sample->offset : hd->source_offset()) + used;
        // The input cursor advances on acceptance. ACE delivers AU i
        // while accepting i+1, or during the final drain.
        if (sample) ++packet;
        if (status == OOA_NEED_INPUT) {
            if (!consume && !hd && !options.ace && !options.hd_file) throw std::runtime_error("DTS probe needs more than one access unit");
            continue;
        }
        std::unique_ptr<ooa_frame, decltype(api.frame_release)> frame(raw, api.frame_release);
        auto info = sized<ooa_frame_info>();
        require(api.frame_info(frame.get(), &info), "frame_info");
        info.access_unit += primed;
        auto dts = sized<ooa_dts_info>();
        require(api.dts_frame_info(frame.get(), &dts), "dts_frame_info");
        if (track) {
            check_dts_sample(api, *track, info, dts);
            sample = &track->samples[info.access_unit];
            info.source_byte_offset = sample->offset;
        }
        const auto aus = dts_group_aus(api, dts);
        if (options.hd_file) check_hd_file_frame(options.file_presentation(), info, aus);
        DtsHdInput::Origin first{};
        if (hd) {
            const bool probe_clock = !consume && (options.exss_presentation || aus > 1);
            first = hd->deliver(info, aus, probe_clock);
            info.source_byte_offset = first.source;
        }
        if (!consume) {
            bool fallback = config.presentation == OOA_DTS_NATIVE_XLL_CORE_V1 && dts.compatibility_fallback;
            if (has_mix_xll(api, dts)) {
                // Stream switches can mute one voice after it has already
                // delivered its first frame. Track each logical asset.
                const auto &xll = dts.exss_xll;
                // Only continuous assets carry readiness across a cut.
                decoded_xll &= xll.asset_mask;
                decoded_xll |= xll.asset_mask & ~(xll.core_mask | xll.muted_mask);
                fallback = decoded_xll != xll.asset_mask;
            }
            if (fallback) {
                // A group ORs the fallback masks of all its intervals.
                // Resolve the first delivery of each asset on physical AUs.
                if (!first_lossless) {
                    if (aus <= 1) continue;
                    const auto stream = hd ? std::optional(hd->container().stream_index()) : std::nullopt;
                    first_lossless = first_xll_presentation(path, stream, options.exss_presentation,
                                                            options.hd->kind, DtsXllGoal::per_asset).units;
                }
                if (*first_lossless >= info.access_unit + std::max(1u, aus)) continue;
            }
            if ((config.presentation == OOA_DTS_NATIVE_HD_OBJECTS_V1 && info.intent == OOA_BASE_AUDIO) ||
                (standalone_xll && !info.base_decoded) || (has_uhd_pbr(dts) && dts.uhd_pbr.muted))
                continue;
            // The track probe outlives both arrays owned by this frame.
            dts.uhd_objects = {};
            dts.uhd_static_metadata = {};
            if (!options.hd || options.hd->kind != DtsHdKind::objects)
                return {info.sample_rate, info.signal_count, info.access_unit != 0, dts, bool(info.scene_bound)};
            // A stream switch during warmup can replace the first ExSS layout.
            // HD object scenes bind the bed first, including four unfolded
            // heights when present. The catalogue counts the compatibility mix.
            auto bed = sized<ooa_element_view>();
            require(api.frame_element(frame.get(), 0, &bed), "frame_element");
            const auto channels = bed.signal_count - (dts.standard_heights ? 4u : 0u);
            return {info.sample_rate, channels, info.access_unit != 0, dts};
        }
        const bool report_xll = standalone_xll ||
                                (config.presentation == OOA_DTS_NATIVE_AUTO_V1 && dts.profile == OOA_DTS_HD_MA);
        auto row = scene_frame(api, frame.get(), info, dts, report_xll);
        if (hd) {
            row["packet"] = first.packet;
            row["packet_position"] = first.position;
            row["packet_offset"] = first.offset;
            row["packet_pts"] = first.pts ? json::value(*first.pts) : json::value(nullptr);
        }
        if (sample) {
            row["decode_time"] = sample->decode_time;
            row["sync"] = sample->sync;
        }
        consume(frame.get(), info, std::move(row));
    }
}
} // namespace cli
