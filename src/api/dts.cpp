// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"

#ifdef OOA_HAVE_DTS_STREAMS
#include "../dts/framer.hpp"
#include "../dts/xll_bed.hpp"
#include "../dts/uhd_layout.hpp"
#include <ooa/dts_scene.hpp>
#include <ooa/dts_uhd_probe.hpp>
#include <ooa/dts_uhd_scene.hpp>
#include <algorithm>
#include <bitset>
#include <optional>
#include <stdexcept>
#include <utility>
#ifdef OOA_HAVE_DTS_ACE
#include "dts_ace.hpp"
#include "../dts/uhd_config.hpp"
#endif
#ifdef OOA_HAVE_DTS_CORE
#include "../dts/native_auto.hpp"
#include "../dts/exss_mix.hpp"
#endif
#ifdef OOA_HAVE_DTS_LBR
#include "../dts/lbr.hpp"
#endif

struct UhdStream {
    ooa::DtsUhdDirectoryProbe directory;
    ooa::DtsUhdSceneDecoder decoder;
};

// A complete, audible interval waiting for filter lookahead. The public
// clocks still point at its start. Partial Core fragments follow it.
struct DtsQueued {
    unsigned bytes{}, aus{}, samples{};
};

struct ooa_dts_reader {
    ooa_dts_reader(const ooa_dts_config& c, std::bitset<256> selected,
                   std::span<const ooa::DtsUhdAdjustment> adjustments)
        : packets(c.input_mode == OOA_ACCESS_UNIT), epoch(c.epoch), origin(c.source_byte_offset), sample(c.start_sample) {
        std::optional<unsigned> programme;
        if (c.required_flags & OOA_DTS_SELECT_EXSS_PRESENTATION) programme = c.exss_presentation;
        if (c.required_flags & OOA_DTS_SELECT_EXPRESS_PRESENTATION) programme = c.express_presentation;
#ifdef OOA_HAVE_DTS_CORE
        const auto select_auto = [&](std::optional<ooa::DtsPresentation> presentation = {}) {
            automatic = std::make_unique<ooa::dts::NativeAutoDecoder>(programme, presentation);
        };
        const auto select_core = [&](ooa::dts::CoreDecoder::Output output) {
            native.emplace(output, ooa::dts::core::JointCoding::automatic, programme);
        };
#endif
        switch (c.presentation) {
        case OOA_DTS_NATIVE_XLL_V1: xll.emplace(programme); break;
#ifdef OOA_HAVE_DTS_ACE
        case OOA_DTS_NATIVE_ACE_V1:
            ace = std::make_unique<host::AceStream>(c.ace, c.required_flags,
                                                    c.required_flags & OOA_DTS_ACE_CHANNEL_MASK ? c.ace_channel_mask : 0u);
            break;
#endif
        case OOA_DTS_UHD_OBJECTS: {
            using Width = ooa::DtsUhdIndexWidth;
            const auto width = c.required_flags & OOA_DTS_UHD_INDEX_LAST ? Width::last_index :
                               c.required_flags & OOA_DTS_UHD_INDEX_COUNT ? Width::count : Width::automatic;
            using Scale = ooa::DtsUhdScale;
            const auto scale = c.required_flags & OOA_DTS_UHD_SCALE_TABLE_25 ? Scale::table_25 :
                               c.required_flags & OOA_DTS_UHD_SCALE_TEXT_19 ? Scale::text_19 : Scale::strict;
            std::optional<uint32_t> ordinal;
            if (c.required_flags & OOA_DTS_SELECT_UHD_PRESENTATION) ordinal = c.uhd_presentation;
            using Points = ooa::DtsUhdNewPoints;
            const auto points = c.required_flags & OOA_DTS_UHD_NEW_POINT_DEFAULTS ? Points::object_defaults :
                                c.required_flags & OOA_DTS_UHD_NEW_POINT_START ? Points::point_start : Points::strict;
            using Order = ooa::DtsUhdBedOrder;
            const auto order = c.required_flags & OOA_DTS_UHD_BED_MASK_ORDER ? Order::mask : Order::strict;
            uhd.emplace(UhdStream{{}, ooa::DtsUhdSceneDecoder(selected, width, scale, ordinal, points, order,
                                                               adjustments)});
            break;
        }
#ifdef OOA_HAVE_DTS_LBR
        case OOA_DTS_NATIVE_EXPRESS_V1:
        case OOA_DTS_NATIVE_EXPRESS_STEREO_V1: {
            using Mix = ooa::dts::lbr::Mix;
            const auto mix = c.presentation == OOA_DTS_NATIVE_EXPRESS_STEREO_V1 ? Mix::embedded_stereo : Mix::original;
            std::optional<unsigned> lfe_bits;
            if (c.required_flags & OOA_DTS_EXPRESS_LFE16) lfe_bits = 16;
            if (c.required_flags & OOA_DTS_EXPRESS_LFE24) lfe_bits = 24;
            express.emplace(programme, mix, ooa::dts::LbrOrder{}, lfe_bits);
            break;
        }
#endif
#ifdef OOA_HAVE_DTS_CORE
#ifdef OOA_HAVE_DTS
        case OOA_DTS_AUTO: select_auto(ooa::DtsPresentation::automatic); break;
        case OOA_DTS_COMPATIBILITY_BED: select_auto(ooa::DtsPresentation::compatibility_bed); break;
        case OOA_DTS_HD_MODE1_V1: select_auto(ooa::DtsPresentation::hd_mode1_v1); break;
        case OOA_DTS_HD_OBJECTS_V1:
            select_auto(c.required_flags == OOA_DTS_HD_EXPANDED_SOURCES ? ooa::DtsPresentation::hd_expanded_sources
                                                                        : ooa::DtsPresentation::hd_objects_v1);
            break;
#endif
        case OOA_DTS_NATIVE_AUTO_V1: select_auto(); break;
        case OOA_DTS_NATIVE_CORE_V1: select_core(ooa::dts::CoreDecoder::Output::core); break;
        case OOA_DTS_NATIVE_EXSS_MIX_V1:
            mix.emplace(*programme, c.required_flags & OOA_DTS_EXSS_MIX_DRC_PERCENT ? c.exss_mix_drc_percent : 100,
                        (c.required_flags & OOA_DTS_EXSS_MIX_RESAMPLE) != 0);
            break;
        case OOA_DTS_NATIVE_MONO_A_V1: select_core(ooa::dts::CoreDecoder::Output::mono_a); break;
        case OOA_DTS_NATIVE_MONO_B_V1: select_core(ooa::dts::CoreDecoder::Output::mono_b); break;
        case OOA_DTS_NATIVE_XLL_CORE_V1: select_core(ooa::dts::CoreDecoder::Output::xll); break;
        case OOA_DTS_NATIVE_HD_OBJECTS_V1: select_core(ooa::dts::CoreDecoder::Output::objects); break;
        case OOA_DTS_NATIVE_FIXED_HEIGHTS_V1: select_core(ooa::dts::CoreDecoder::Output::fixed_heights); break;
        case OOA_DTS_NATIVE_ES_V1: select_core(ooa::dts::CoreDecoder::Output::es); break;
#ifdef OOA_HAVE_DTS_X96
        case OOA_DTS_NATIVE_96_24_V1: select_core(ooa::dts::CoreDecoder::Output::x96); break;
#endif
#ifdef OOA_HAVE_DTS_HRA
        case OOA_DTS_NATIVE_HRA_V1: select_core(ooa::dts::CoreDecoder::Output::hra); break;
#endif
#endif
        }
    }

    ooa_dts_reader(const ooa_dts_reader& source, uint64_t new_epoch)
        : phase(source.phase), packets(source.packets), framer(source.framer.checkpoint()), xll(source.xll),
#ifdef OOA_HAVE_DTS_LBR
          express(source.express),
#endif
#ifdef OOA_HAVE_DTS_CORE
          native(source.native), mix(source.mix),
#endif
          rate(source.rate), roles(source.roles),
          epoch(new_epoch), origin(source.origin), bytes(source.bytes), au(source.au),
          sequence(source.sequence), core_pending_bytes(source.core_pending_bytes), sample(source.sample) {
#ifdef OOA_HAVE_DTS_CORE
        if (source.automatic) automatic = std::make_unique<ooa::dts::NativeAutoDecoder>(*source.automatic);
#endif
        if (source.uhd)
            uhd.emplace(UhdStream{source.uhd->directory, source.uhd->decoder.clone(new_epoch)});
#ifdef OOA_HAVE_DTS_ACE
        if (source.ace) ace = std::make_unique<host::AceStream>(*source.ace);
#endif
    }

    enum class Phase { initial, feeding, draining };
    Phase phase{};
    bool packets{};
    ooa::dts::Framer framer;
    std::optional<ooa::dts::XllBedDecoder> xll;
    std::optional<UhdStream> uhd;
#ifdef OOA_HAVE_DTS_ACE
    std::unique_ptr<host::AceStream> ace;
#endif
#ifdef OOA_HAVE_DTS_LBR
    std::optional<ooa::dts::LbrDecoder> express;
#endif
#ifdef OOA_HAVE_DTS_CORE
    std::optional<ooa::dts::CoreDecoder> native;
    std::optional<ooa::dts::ExssMixDecoder> mix;

    std::unique_ptr<ooa::dts::NativeAutoDecoder> automatic;

    const ooa::dts::CoreDecoder* core() const noexcept {
        return automatic ? automatic->core() : native ? &*native : nullptr;
    }
    unsigned pending_core_aus(bool include_preroll = true) const noexcept {
        if (const auto* decoder = core()) return decoder->pending_core_aus(include_preroll);
        return mix ? mix->pending_core_aus(include_preroll) : 0;
    }
#endif
    const ooa::dts::XllBedDecoder* standalone() const noexcept {
#ifdef OOA_HAVE_DTS_CORE
        if (automatic) return automatic->standalone();
#endif
        return xll ? &*xll : nullptr;
    }
    ooa::DtsPcmResult decode(std::span<const uint8_t> packet, bool preroll = false) {
#ifdef OOA_HAVE_DTS_LBR
        if (express) return express->decode(packet);
#endif
#ifdef OOA_HAVE_DTS_CORE
        if (automatic) return automatic->decode(packet, preroll);
        if (native) return native->decode(packet, preroll);
        if (mix) return mix->decode(packet, preroll);
#endif
        return xll->standalone(packet, preroll);
    }

    const ooa::dts::ExssSelection* programme() const noexcept {
#ifdef OOA_HAVE_DTS_CORE
        if (automatic) return &automatic->selection();
        if (native) return &native->selection();
        if (mix) return &mix->selection();
#endif
#ifdef OOA_HAVE_DTS_LBR
        if (express) return &express->selection();
#endif
        return xll ? &xll->selection() : nullptr;
    }

    bool missing_xll() const noexcept {
#ifdef OOA_HAVE_DTS_CORE
        if (automatic) return automatic->missing_xll();
        if (native) return native->missing_xll();
        if (mix) return mix->missing_xll();
#endif
        return xll && xll->missing_xll();
    }

    DtsQueued queued_mix() const noexcept {
#ifdef OOA_HAVE_DTS_CORE
        if (mix) return {mix->held_bytes(), mix->held_aus(), mix->held_samples()};
#endif
        return {};
    }

    uint32_t rate{};
    std::vector<ooa::SpeakerRole> roles;
    uint64_t epoch{}, origin{}, bytes{}, au{}, sequence{};
    uint32_t core_pending_bytes{};
    int64_t sample{};
    ooa_diagnostic diagnostic{};
};
#else
struct ooa_dts_reader {};
#endif

namespace host {
#ifdef OOA_HAVE_DTS_STREAMS
namespace {
using Phase = ooa_dts_reader::Phase;

ooa_dts_uhd_clock uhd_clock(unsigned rate, unsigned ticks, bool sync, std::optional<uint64_t> code) noexcept {
    const auto value = code.value_or(0);
    return {rate, ticks, sync, code.has_value(), static_cast<uint32_t>(value >> 32), static_cast<uint32_t>(value)};
}

// Decoder diagnostics are null-terminated literals with static lifetime.
ooa_status fail(ooa_dts_reader& r, ooa_status status, uint32_t stage,
                const char* message, uint64_t offset, DtsQueued ahead = {}) noexcept {
    auto& d = r.diagnostic;
    d.status = status;
    d.stage = stage;
    d.epoch = r.epoch;
    d.message = message;
    // Preroll precedes the supplied timeline. Its packet has no declared
    // source offset, AU number or sample position.
    if (r.phase == Phase::initial) return status;
    d.au_known = d.sample_known = 1;
    d.access_unit = r.au + ahead.aus;
#ifdef OOA_HAVE_DTS_CORE
    if (r.core_pending_bytes) d.access_unit += r.pending_core_aus(false);
#endif
    d.sample = r.sample + ahead.samples;
    if (offset <= UINT64_MAX - r.origin) {
        d.byte_known = 1;
        d.source_byte_offset = r.origin + offset;
    }
    return status;
}

ooa_status framing_error(ooa_dts_reader& r, std::string_view error, uint64_t offset, DtsQueued ahead = {}) {
    const auto code = error.starts_with("truncated_") ? OOA_TRUNCATED
                    : error.starts_with("unsupported_") ? OOA_UNSUPPORTED : OOA_CORRUPT;
    return fail(r, code, OOA_STAGE_FRAMING, error.data(), offset, ahead);
}

ooa_status channel_error(ooa_dts_reader& r, const ooa::DtsPcmResult& pcm, DtsQueued ahead = {}) {
    using enum ooa::DtsDecodeFailure;
    const auto offset = r.bytes + ahead.bytes + r.core_pending_bytes + pcm.error_offset;
    const auto* reason = pcm.error.data();
    switch (pcm.failure) {
    case framing: return framing_error(r, pcm.error, offset, ahead);
    case unsupported: return fail(r, OOA_UNSUPPORTED, OOA_STAGE_BASE, reason, offset, ahead);
    case heights: return fail(r, OOA_CORRUPT, OOA_STAGE_RECONSTRUCTION, reason, offset, ahead);
    case unsupported_heights: return fail(r, OOA_UNSUPPORTED, OOA_STAGE_RECONSTRUCTION, reason, offset, ahead);
    case backend: return fail(r, OOA_DEPENDENCY_ERROR, OOA_STAGE_BASE, reason, offset, ahead);
    case allocation: return fail(r, OOA_OUT_OF_MEMORY, OOA_STAGE_BASE, reason, offset, ahead);
    default: return fail(r, OOA_CORRUPT, OOA_STAGE_BASE, reason, offset, ahead);
    }
}

ooa_status uhd_error(ooa_dts_reader& r, const ooa::DtsUhdSceneResult& scene) {
    using Stage = ooa::DtsUhdSceneStage;
    const auto stage = scene.stage == Stage::audio ? OOA_STAGE_BASE :
                       scene.stage == Stage::metadata ? OOA_STAGE_CARRIER :
                       scene.stage == Stage::timeline ? OOA_STAGE_TIMELINE : OOA_STAGE_BINDING;
    const auto code = scene.error.starts_with("dts_uhd_adjustment_") ? OOA_INVALID_ARGUMENT :
                      scene.error.starts_with("unsupported_") ? OOA_UNSUPPORTED :
                      scene.stage == Stage::binding ? OOA_BINDING_UNRESOLVED : OOA_CORRUPT;
    return fail(r, code, stage, scene.error.data(), r.bytes);
}

ooa_dts_uhd_object object_view(const ooa::DtsUhdObjectProperties& object) {
    ooa_dts_uhd_object result{};
    result.struct_size = sizeof(result);
    result.object_id = object.object_id;
    result.presentation_index = object.presentation_index;
    result.object_type = object.object_type;
    result.importance = object.importance;
    if (const auto& loudness = object.loudness) {
        result.loudness_present = 1;
        result.loudness_code = loudness->code;
        result.integrated_loudness = loudness->integrated_loudness;
        result.match_replaced = loudness->match_replaced;
        result.match_similar = loudness->match_similar;
    }
    if (const auto& interaction = object.interaction) {
        result.interactive = 1;
        result.limits_present = interaction->limits_present;
        result.max_boost_db = interaction->max_boost_db;
        result.max_attenuation_db = interaction->max_attenuation_db;
        result.max_azimuth_delta = interaction->max_azimuth_delta;
        result.max_elevation_delta = interaction->max_elevation_delta;
    }
    return result;
}

void build_static_views(ooa_frame& frame, std::span<const ooa::DtsUhdStaticMetadata> records) {
    frame.uhd_static_metadata.reserve(records.size());
    for (const auto& md : records) {
        auto& row = frame.uhd_static_metadata.emplace_back();
        row.struct_size = sizeof(row);
        row.presentation_index = md.presentation_index;
        row.packet_count = md.packet_count;
        row.packet_bytes = md.packet_bytes;
        row.packets_received = md.packets_received;
        row.update = md.update;
        row.reused = md.reused;
        row.complete = md.complete;
        row.nominal = md.nominal;
        row.measurement_count = md.measurement_count;
        row.available_measurements = static_cast<uint32_t>(md.measurements.size());
        for (size_t i = 0; i < md.measurements.size(); ++i) {
            const auto& m = md.measurements[i];
            row.measurements[i] = {m.loudness_code, m.asset_type, m.measurement_type, m.integrated_loudness};
        }
        if (!md.complete) continue;
        row.offline_present = md.offline.has_value();
        row.offline = md.offline.value_or(false);
        for (size_t i = 0; i < md.profiles.size(); ++i) {
            const auto& p = md.profiles[i];
            auto& out = row.profiles[i];
            out.curve_present = p.curve_index.has_value();
            out.curve_index = p.curve_index.value_or(0);
            out.curve_code = p.curve_code;
            std::ranges::copy(p.curve_parameters, out.curve_parameters);
            if (p.smoothing_codes) {
                out.smoothing_present = 1;
                std::ranges::copy(*p.smoothing_codes, out.smoothing_codes);
                std::ranges::copy(p.smoothing_parameters, out.smoothing_parameters);
            }
        }
    }
    frame.dts.uhd_static_metadata = array(frame.uhd_static_metadata);
}

ooa_status deliver(ooa_dts_reader& r, std::shared_ptr<const ooa::SceneFrame> scene,
                   ooa_dts_info metadata, uint32_t intent, ooa_frame** out,
                   const ooa_dts_ace_info* ace = nullptr,
                   std::span<const ooa::DtsUhdStaticMetadata> records = {},
                   std::span<const ooa::DtsUhdObjectProperties> objects = {}) {
    auto frame = std::make_unique<ooa_frame>();
    frame->scene = std::move(scene);
    auto& info = frame->info;
    fill_info(info, frame->scene->data().info);
    info.profile = OOA_SCENE_PROFILE;
    info.intent = intent;
    info.source_known = 1;
    info.base_decoded = !metadata.uhd_pbr.muted && !(metadata.hd_au_flags & OOA_DTS_HD_XLL_MUTED);
    info.scene_bound = !metadata.uhd_pbr.muted && (!ace || ace->binding != OOA_DTS_ACE_PARTIAL);
    if (ace) frame->ace = std::make_unique<ooa_dts_ace_info>(*ace);
    info.sequence = r.sequence;
    info.access_unit = r.au;
    info.source_byte_offset = r.origin + r.bytes;
    frame->dts = metadata;
    if (!objects.empty()) {
        frame->uhd_objects.reserve(objects.size());
        for (const auto& object : objects) frame->uhd_objects.push_back(object_view(object));
        frame->dts.uhd_objects = array(frame->uhd_objects);
    }
    if (!records.empty()) build_static_views(*frame, records);
    build_views(*frame);
    ++r.sequence;
    r.au += std::max(1u, metadata.exss_core_aus);
    r.sample += info.sample_count;
    r.bytes += metadata.access_unit_bytes;
    *out = frame.release();
    return OOA_OK;
}

void record_object(ooa_dts_info& metadata, unsigned id, bool active) {
    const auto bit = UINT32_C(1) << (id % 32);
    metadata.available_ids[id / 32] |= bit;
    if (active) metadata.active_ids[id / 32] |= bit;
}

ooa_status emit_channels(ooa_dts_reader& r, ooa::DtsPcmResult& pcm, ooa_dts_info metadata, ooa_frame** out);

ooa_status decode_unit(ooa_dts_reader& r, std::span<const uint8_t> packet,
                       const ooa::DtsUhdDirectory& directory, ooa_frame** out) {
    const auto queued = r.queued_mix();
    const auto offset = r.bytes + queued.bytes + r.core_pending_bytes;
    if (packet.size() > UINT64_MAX - r.origin - offset)
        return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_INPUT, "DTS byte offset overflow", offset, queued);
    ooa_dts_info metadata{};
    metadata.access_unit_bytes = static_cast<uint32_t>(packet.size());
    if (r.uhd) {
        const auto record = [&](unsigned id, bool active) { record_object(metadata, id, active); };
        if (r.sample > INT64_MAX - directory.samples)
            return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_TIMELINE, "DTS sample clock overflow", r.bytes);
        auto scene = r.uhd->decoder.decode(directory, r.epoch, r.sample);
        if (!scene) return uhd_error(r, scene);
        metadata.profile = OOA_DTS_UHD_XLL;
        metadata.uhd_clock = uhd_clock(directory.clock_rate, directory.frame_duration,
                                       directory.sync_frame, directory.time_code);
        if (const auto& p = directory.pbr)
            metadata.uhd_pbr = {1, p->sync_present, p->sync_offset_bytes, p->initial_delay_frames,
                                p->buffer_bytes, p->payload_bytes, p->buffered_bytes, p->muted};
        metadata.uhd_presentation_count = static_cast<uint32_t>(directory.presentations.size());
        metadata.uhd_selectable_mask = scene.selectable_mask;
        metadata.uhd_presentation_mask = scene.presentation_mask;
        metadata.uhd_presentation_index = scene.presentation_index.value_or(UINT32_MAX);
        metadata.uhd_waveform_count = scene.waveform_count;
        for (const auto& studio : scene.metadata.studios)
            metadata.uhd_studios[studio.presentation_index] = {
                studio.radius_m, studio.horizontal_angle_deg, studio.aspect_ratio};
        if (const auto& table = scene.metadata.presentation_scale) {
            metadata.uhd_scale_mode = r.uhd->decoder.scale() == ooa::DtsUhdScale::table_25
                                         ? OOA_DTS_UHD_SCALE_TABLE_25 : OOA_DTS_UHD_SCALE_TEXT_19;
            for (unsigned i = 0; i < table->size(); ++i) {
                if (const auto code = (*table)[table->size() - 1 - i]) {
                    metadata.uhd_scale_mask |= 1u << i;
                    metadata.uhd_scale_codes[i] = *code;
                }
            }
        }
        if (scene.catalogue_ids.any()) {
            for (unsigned id = 0; id < scene.catalogue_ids.size(); ++id)
                if (scene.catalogue_ids[id]) record(id, false);
        }
        bool points = false, fields = false;
        for (const auto& source : scene.metadata.sources) {
            record(source.object_id, source.active);
            points |= source.active;
        }
        for (const auto& field : scene.metadata.hoa) {
            record(field.object_id, field.active);
            fields |= field.active;
        }
        uint32_t channel_mask = 0;
        for (const auto& bed : scene.metadata.beds) {
            record(bed.object_id, bed.active);
            if (bed.active) channel_mask |= ooa::dts::uhd_channel_mask(bed.layout);
        }
        // Annex B describes the first selectable presentation. A single
        // implicit AP can also have a clear selectable bit.
        if (scene.presentation_index && !(scene.selectable_mask & ((1u << *scene.presentation_index) - 1))) {
            if ((fields && points) || ((fields || points) && channel_mask))
                metadata.uhd_default_representation = 7;
            else if (fields || points)
                metadata.uhd_default_representation = fields ? 4u : 6u;
            else
                metadata.uhd_default_channel_mask = channel_mask;
        }
        for (const auto& group : scene.metadata.groups) record(group.id, group.active);
        return deliver(r, std::move(scene.frame), metadata, OOA_COMPLETE_SCENE, out, nullptr,
                       scene.metadata.static_metadata, scene.metadata.properties);
    }
    auto pcm = r.decode(packet);
#ifdef OOA_HAVE_DTS_CORE
    if (r.core() || r.mix) {
        // At most eight physical AUs. Keep the source origin stationary
        // until every byte of the selected Core frame is owned.
        if (r.pending_core_aus()) {
            if (!pcm.error.empty()) return channel_error(r, pcm, queued);
            r.core_pending_bytes += metadata.access_unit_bytes;
            return OOA_NEED_INPUT;
        }
        // Once joined, a coding error belongs to the complete frame.
        // Its byte offset and AU index start at the first regular AU.
        metadata.access_unit_bytes += std::exchange(r.core_pending_bytes, 0u);
        if (r.mix && r.mix->holding() && pcm.error.empty()) {
            // The newly held group follows the previous group in sample
            // time, irrespective of their physical lengths or byte sizes.
            if (r.sample + queued.samples > INT64_MAX - r.mix->held_samples())
                return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_TIMELINE, "DTS sample clock overflow",
                            r.bytes + queued.bytes, queued);
            if (!pcm) return OOA_NEED_INPUT;
            metadata.access_unit_bytes = queued.bytes;
        }
    }
#endif
    if (!pcm) return channel_error(r, pcm, queued);
    return emit_channels(r, pcm, metadata, out);
}

ooa_status emit_channels(ooa_dts_reader& r, ooa::DtsPcmResult& pcm, ooa_dts_info metadata, ooa_frame** out) {
    // A scheduled Core-only interval can precede a wider XLL bed. Its
    // speakers describe only the current frame, never the lossless layout.
    bool waiting = false;
#ifdef OOA_HAVE_DTS_CORE
    const auto* core = r.core();
    waiting = core && core->waiting_for_xll();
#endif
    if (r.au && (r.rate != pcm.sample_rate || (!waiting && !r.roles.empty() && r.roles != pcm.speakers)))
        return fail(r, OOA_UNSUPPORTED, OOA_STAGE_TIMELINE, "DTS format changed within epoch", r.bytes);
    if (r.sample > INT64_MAX - pcm.frames)
        return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_TIMELINE, "DTS sample clock overflow", r.bytes);
    auto scene = ooa::bind_dts_scene(pcm, r.epoch, r.sample);
    if (!scene)
        return fail(r, OOA_BINDING_UNRESOLVED, OOA_STAGE_BINDING, "DTS scene binding failed", r.bytes);

    metadata.profile = static_cast<uint32_t>(pcm.profile);
    metadata.core_padding_samples = pcm.core_padding_samples;
    if (const auto* selection = r.programme(); selection && selection->asset_id)
        metadata.exss = {1, *selection->presentation, *selection->asset_id};
#ifdef OOA_HAVE_DTS_CORE
    if (core) metadata.exss_core_aus = core->exss_core_aus();
    if (r.mix) {
        metadata.exss_core_aus = r.mix->exss_core_aus();
        metadata.exss_mix_lookahead_samples = r.mix->lookahead_samples();
        metadata.exss_asset_mask = r.mix->asset_mask();
        const auto& drc = r.mix->drc_report();
        metadata.exss_drc = {drc.requested_percent, drc.asset_mask, drc.rev2_mask, drc.custom_mask};
        const auto& xll = r.mix->xll_report();
        metadata.exss_xll = {xll.asset_mask, xll.core_mask, xll.muted_mask, xll.fade_in_mask};
        if (r.mix->muted()) metadata.hd_au_flags |= OOA_DTS_HD_XLL_MUTED;
        if (r.mix->fade_in()) metadata.hd_au_flags |= OOA_DTS_HD_XLL_FADE_IN;
    }
#endif
    metadata.standard_heights = pcm.standard_heights;
    metadata.compatibility_fallback = pcm.compatibility_fallback;
    metadata.hd_fold = static_cast<uint32_t>(pcm.hd_fold);
    metadata.hd_declarations = pcm.hd_declarations;
    metadata.hd_position_mask = pcm.hd_position_mask;
    if (pcm.hd_static_fields) metadata.hd_au_flags |= OOA_DTS_HD_STATIC_FIELDS;
    if (pcm.hd_core_residual) metadata.hd_au_flags |= OOA_DTS_HD_CORE_RESIDUAL;
    if (pcm.xll_muted) metadata.hd_au_flags |= OOA_DTS_HD_XLL_MUTED;
    if (pcm.xll_fade_in) metadata.hd_au_flags |= OOA_DTS_HD_XLL_FADE_IN;
    for (const auto& object : pcm.objects) record_object(metadata, object.index, true);
    r.rate = pcm.sample_rate;
    if (waiting) r.roles.clear();
    else if (!r.au || r.roles.empty()) r.roles = std::move(pcm.speakers);
    const auto intent = pcm.objects.empty() ? OOA_BASE_AUDIO : OOA_COMPLETE_SCENE;
    return deliver(r, std::move(scene.frame), metadata, intent, out);
}

ooa_status drain_channels(ooa_dts_reader& r, ooa_frame** out) {
#ifdef OOA_HAVE_DTS_CORE
    const auto queued = r.queued_mix();
    if (r.pending_core_aus())
        return framing_error(r, "truncated_dts_exss_core", r.bytes + queued.bytes + r.core_pending_bytes, queued);
    if (r.mix && r.mix->holding()) {
        auto pcm = r.mix->finish();
        if (!pcm.error.empty()) return channel_error(r, pcm);
        if (pcm) {
            ooa_dts_info metadata{};
            metadata.access_unit_bytes = queued.bytes;
            return emit_channels(r, pcm, metadata, out);
        }
    }
#endif
    return OOA_END;
}

template<class Probe, class Frame>
ooa::dts::Framer::Result uhd_packet(std::span<const uint8_t> packet, uint64_t offset, Probe& probe, Frame& frame) {
    using Status = ooa::DtsProbeStatus;
    auto parsed = probe.probe_frame(packet, true);
    if (parsed.status != Status::frame_ready)
        return {parsed.status, packet.size(), offset, parsed.error};
    if (parsed.consumed_bytes != packet.size())
        return {Status::error, packet.size(), offset + parsed.consumed_bytes, "trailing_dts_uhd_data"};
    frame = std::move(parsed.frame);
    return {Status::frame_ready, packet.size(), offset, {}, packet};
}

#ifdef OOA_HAVE_DTS_ACE
ooa_status emit_ace(ooa_dts_reader& r, std::span<const ooa::dts::ace::Plane> block, ooa_frame** out) {
    auto& ace = *r.ace;
    auto scene = ace.scene(block, r.epoch, r.sample);
    if (!scene)
        return fail(r, OOA_BINDING_UNRESOLVED, OOA_STAGE_BINDING, "ACE scene binding failed", r.bytes);
    ooa_dts_info metadata{};
    metadata.profile = OOA_DTS_UHD_ACE;
    const auto& timing = scene.frame->data().info;
    metadata.uhd_clock = uhd_clock(timing.sample_rate, timing.sample_count,
                                   ace.info.sync_frame, ace.pending_time_code);
    metadata.access_unit_bytes = ace.pending_bytes;
    ace.pending_bytes = 0;
    return deliver(r, std::move(scene.frame), metadata, OOA_BASE_AUDIO, out, &ace.info,
                   {ace.pending_static.get(), ace.pending_static ? 1u : 0u});
}

ooa_status process_ace(ooa_dts_reader& r, std::span<const uint8_t> input, uint32_t* consumed, ooa_frame** out) {
    using Status = ooa::DtsProbeStatus;
    auto& ace = *r.ace;
    const bool preroll = r.phase == Phase::initial;
    // r.bytes and r.sample identify the next *output*. A framing or
    // payload error, however, belongs to the AU after any pending PCM.
    for (;;) {
        const auto offset = r.bytes + ace.pending_bytes;
        const auto ahead = ace.pending_bytes ? DtsQueued{ace.pending_bytes, 1, ace.info.lookahead_samples} : DtsQueued{};
        ooa::DtsUhdFrame header;
        const auto chunk = r.packets || preroll ? uhd_packet(input, offset, ace.probe, header)
                                               : r.framer.read_uhd(input, ace.probe, header);
        if (consumed) *consumed += static_cast<uint32_t>(chunk.consumed_bytes);
        if (chunk.status == Status::need_more) return OOA_NEED_INPUT;
        if (chunk.status == Status::error) return framing_error(r, chunk.error, chunk.byte_offset, ahead);
        if (chunk.status == Status::end) {
            if (!ace.pending_bytes) return OOA_END;
            try {
                return emit_ace(r, ace.decoder.finish(), out);
            } catch (std::string_view error) {
                return fail(r, OOA_CORRUPT, OOA_STAGE_BASE, error.data(), r.bytes);
            }
        }
        if (!preroll) {
            if (header.frame_bytes > UINT64_MAX - r.origin - offset)
                return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_INPUT, "ACE byte offset overflow", offset, ahead);
            if (r.sample + ahead.samples > INT64_MAX - header.samples)
                return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_TIMELINE, "ACE sample clock overflow", offset, ahead);
        }
        auto stage = OOA_STAGE_CARRIER;
        std::span<const ooa::dts::ace::Plane> block;
        std::optional<AceStream> replacement;
        try {
            const auto packet = ooa::dts::ace::parse_packet(header, chunk.unit, ace.decoder.format(),
                                                             {ace.channel_mask, ace.source()});
            // The hint disambiguates overlapping prefixes. An unambiguous
            // header must also agree with the track, before the AU is queued.
            if (header.sync_frame && ace.channel_mask && ooa::dts::uhd_channel_mask(packet.layout) != ace.channel_mask)
                return fail(r, OOA_CORRUPT, OOA_STAGE_CARRIER, "invalid_ace_channel_mask_mismatch", offset, ahead);
            // Prime the new set independently. The pending AU still owns
            // the old stream order, inverse transforms and matrix rows.
            if (packet.replaces_layout) {
                replacement.emplace(ace.options, ace.flags, ace.channel_mask);
                replacement->probe = ace.probe;
            }
            auto& incoming = replacement ? *replacement : ace;
            if (!incoming.info.channel_count) {
                stage = OOA_STAGE_BINDING;
                incoming.bind(packet);
            }
            if (header.sync_frame && !incoming.bind_rem(packet))
                return fail(r, OOA_UNSUPPORTED, OOA_STAGE_BINDING, "unsupported_ace_rem_row_order", offset, ahead);
            stage = OOA_STAGE_BASE;
            block = incoming.decoder.decode(packet, header.sync_frame);
            if (replacement) block = ace.decoder.finish();
        } catch (std::string_view error) {
            const auto status = stage == OOA_STAGE_BINDING ? OOA_BINDING_UNRESOLVED
                              : error.starts_with("unsupported_") ? OOA_UNSUPPORTED : OOA_CORRUPT;
            return fail(r, status, stage, error.data(), offset, ahead);
        }
        // The first regular AU after preroll finishes the last warm-up
        // block. Only audio queued by regular input has a timeline.
        const auto status = ace.pending_bytes ? emit_ace(r, block, out) : OOA_NEED_INPUT;
        const bool layout_change = replacement.has_value();
        if (layout_change) ace = std::move(*replacement);
        if (preroll) return OOA_OK;
        ace.remember(header, layout_change);
        if (status != OOA_NEED_INPUT || chunk.consumed_bytes == input.size()) return status;
        input = input.subspan(chunk.consumed_bytes);
    }
}
#endif

ooa_status process(ooa_dts_reader& r, std::span<const uint8_t> input, uint32_t* consumed,
                   ooa_frame** out) noexcept {
    const bool finish = input.empty();
    if (r.diagnostic.status != OOA_OK || (r.phase == Phase::draining && !finish)) return OOA_INVALID_STATE;
#ifdef OOA_HAVE_DTS_CORE
    if (r.phase == Phase::initial &&
        ((finish && r.pending_core_aus()) || (r.core() && r.core()->needs_complete_preroll())))
        return framing_error(r, "truncated_dts_exss_core_preroll", 0);
#endif
    r.phase = finish ? Phase::draining : Phase::feeding;
    const auto status = guarded([&]() -> ooa_status {
#ifdef OOA_HAVE_DTS_ACE
        if (r.ace) return process_ace(r, input, consumed, out);
#endif
        ooa::DtsUhdDirectory directory;
        if (r.packets && !r.uhd) {
            if (finish) return drain_channels(r, out);
            *consumed = static_cast<uint32_t>(input.size());
            return decode_unit(r, input, directory, out);
        }
        const auto* programme = r.programme();
        for (;;) {
            const auto chunk = r.packets ? uhd_packet(input, r.bytes, r.uhd->directory, directory)
                               : r.uhd ? r.framer.read_uhd(input, r.uhd->directory, directory)
                                       : programme ? r.framer.read_exss_chain(input, programme)
                                       : finish ? r.framer.finish() : r.framer.push(input);
            if (consumed) *consumed += static_cast<uint32_t>(chunk.consumed_bytes);
            switch (chunk.status) {
            case ooa::DtsProbeStatus::need_more: return OOA_NEED_INPUT;
            case ooa::DtsProbeStatus::end: return drain_channels(r, out);
            case ooa::DtsProbeStatus::error: return framing_error(r, chunk.error, chunk.byte_offset, r.queued_mix());
            case ooa::DtsProbeStatus::frame_ready: break;
            }
            const auto decoded = decode_unit(r, chunk.unit, directory, out);
            if (decoded != OOA_NEED_INPUT) return decoded;
            // A byte-stream chunk can contain more than one Core fragment.
            // NEED_INPUT promises that the caller has no suffix to resubmit.
            input = input.subspan(chunk.consumed_bytes);
            if (!finish && input.empty()) return OOA_NEED_INPUT;
        }
    });
    // Preloaded bytes for a later AU do not extend the timeline. A
    // stream ending entirely in recovery or mute has no lossless result.
    if (status == OOA_END && r.au && r.missing_xll())
        return framing_error(r, "truncated_dts_xll_initial_delay", r.bytes);
    if (status < 0 && r.diagnostic.status == OOA_OK)
        return fail(r, status, OOA_STAGE_HOST_DELIVERY, "DTS worker failed", r.bytes);
    return status;
}
} // namespace
#endif

ooa_status OOA_CALL dts_create(const ooa_dts_config* config, ooa_dts_reader** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
#ifdef OOA_HAVE_DTS_STREAMS
    ooa_dts_config c{};
    if (auto status = input(config, c, sizeof(uint32_t)); status != OOA_OK) return status;
    const bool express = c.presentation == OOA_DTS_NATIVE_EXPRESS_V1 ||
                         c.presentation == OOA_DTS_NATIVE_EXPRESS_STEREO_V1;
    auto selection = c.required_flags;
    if (c.presentation == OOA_DTS_NATIVE_EXPRESS_V1) {
        constexpr uint32_t precision = OOA_DTS_EXPRESS_LFE16 | OOA_DTS_EXPRESS_LFE24;
        if ((selection & precision) == precision) return OOA_UNSUPPORTED;
        selection &= ~precision;
    }
    if (c.presentation == OOA_DTS_UHD_OBJECTS) {
        if (!dts_uhd_flags(c.required_flags & ~OOA_DTS_UHD_ADJUSTMENTS)) return OOA_UNSUPPORTED;
        if (c.required_flags & OOA_DTS_SELECT_UHD_PRESENTATION) {
            if (c.struct_size < OOA_END_FIELD(ooa_dts_config, uhd_presentation)) return OOA_ABI_MISMATCH;
            if (c.uhd_presentation >= 32) return OOA_INVALID_ARGUMENT;
        }
    } else if (c.presentation == OOA_DTS_NATIVE_ACE_V1) {
        if (c.required_flags & ~(OOA_DTS_UHD_BED_MASK_ORDER | OOA_DTS_ACE_CHANNEL_MASK | OOA_DTS_ACE_ENVELOPE_V1))
            return OOA_UNSUPPORTED;
    } else if (selection == OOA_DTS_SELECT_EXSS_PRESENTATION ||
               (c.presentation == OOA_DTS_NATIVE_EXSS_MIX_V1 &&
                (c.required_flags & ~(OOA_DTS_EXSS_MIX_DRC_PERCENT | OOA_DTS_EXSS_MIX_RESAMPLE)) ==
                    OOA_DTS_SELECT_EXSS_PRESENTATION)) {
        if (c.presentation < OOA_DTS_NATIVE_CORE_V1) return OOA_UNSUPPORTED;
        if (c.struct_size < OOA_END_FIELD(ooa_dts_config, exss_presentation)) return OOA_ABI_MISMATCH;
        if (c.exss_presentation >= 8) return OOA_INVALID_ARGUMENT;
        if (c.required_flags & OOA_DTS_EXSS_MIX_DRC_PERCENT) {
            if (c.struct_size < OOA_END_FIELD(ooa_dts_config, exss_mix_drc_percent)) return OOA_ABI_MISMATCH;
            if (c.exss_mix_drc_percent > 100) return OOA_INVALID_ARGUMENT;
        }
    } else if (selection == OOA_DTS_SELECT_EXPRESS_PRESENTATION) {
        if (!express) return OOA_UNSUPPORTED;
        if (c.struct_size < OOA_END_FIELD(ooa_dts_config, express_presentation)) return OOA_ABI_MISMATCH;
        if (c.express_presentation >= 8) return OOA_INVALID_ARGUMENT;
    } else if (selection &&
               !(selection == OOA_DTS_HD_EXPANDED_SOURCES && c.presentation == OOA_DTS_HD_OBJECTS_V1)) {
        return OOA_UNSUPPORTED;
    }
    if (c.input_mode > OOA_BYTE_STREAM || c.presentation > OOA_DTS_NATIVE_AUTO_V1)
        return OOA_INVALID_ARGUMENT;
    if (c.presentation == OOA_DTS_NATIVE_EXSS_MIX_V1 && !c.required_flags)
        return OOA_INVALID_ARGUMENT;
    if (c.presentation == OOA_DTS_NATIVE_ACE_V1) {
#ifndef OOA_HAVE_DTS_ACE
        return OOA_UNSUPPORTED;
#else
        if (c.required_flags & OOA_DTS_ACE_CHANNEL_MASK) {
            if (c.struct_size < OOA_END_FIELD(ooa_dts_config, ace_channel_mask)) return OOA_ABI_MISMATCH;
            if (!ooa::dts::valid_ace_channel_mask(c.ace_channel_mask)) return OOA_INVALID_ARGUMENT;
        }
        if (c.ace.prediction > OOA_DTS_ACE_UNARY21 || c.ace.source_count > OOA_DTS_ACE_MAX_CHANNELS)
            return OOA_INVALID_ARGUMENT;
        std::bitset<OOA_BOTTOM_FRONT_RIGHT + 1> roles;
        for (uint32_t i = 0; i < c.ace.source_count; ++i) {
            const auto role = c.ace.source_roles[i];
            if (role == OOA_DTS_ACE_UNKNOWN_ROLE) continue;
            if (role > OOA_BOTTOM_FRONT_RIGHT || role == OOA_CUSTOM || roles[role]) return OOA_INVALID_ARGUMENT;
            roles.set(role);
        }
#endif
    } else if (c.ace.prediction || c.ace.source_count) {
        return OOA_INVALID_ARGUMENT;
    }
#ifndef OOA_HAVE_DTS
    if (c.presentation < OOA_DTS_NATIVE_CORE_V1 && c.presentation != OOA_DTS_UHD_OBJECTS) return OOA_UNSUPPORTED;
#endif
#ifndef OOA_HAVE_DTS_LBR
    if (express) return OOA_UNSUPPORTED;
#endif
#ifndef OOA_HAVE_DTS_CORE
    if ((c.presentation >= OOA_DTS_NATIVE_CORE_V1 && c.presentation <= OOA_DTS_NATIVE_HRA_V1) ||
        c.presentation == OOA_DTS_NATIVE_MONO_A_V1 || c.presentation == OOA_DTS_NATIVE_MONO_B_V1 ||
        c.presentation == OOA_DTS_NATIVE_EXSS_MIX_V1 || c.presentation == OOA_DTS_NATIVE_AUTO_V1)
        return OOA_UNSUPPORTED;
#else
#ifndef OOA_HAVE_DTS_X96
    if (c.presentation == OOA_DTS_NATIVE_96_24_V1) return OOA_UNSUPPORTED;
#endif
#ifndef OOA_HAVE_DTS_HRA
    if (c.presentation == OOA_DTS_NATIVE_HRA_V1) return OOA_UNSUPPORTED;
#endif
#endif
    std::bitset<256> selected;
    if (c.required_flags & OOA_DTS_SELECT_OBJECTS) {
        if (c.struct_size < OOA_END_FIELD(ooa_dts_config, object_ids)) return OOA_ABI_MISMATCH;
        if (!c.object_count || c.object_count > OOA_DTS_MAX_OBJECT_IDS) return OOA_INVALID_ARGUMENT;
        for (uint32_t i = 0; i < c.object_count; ++i) {
            const auto id = c.object_ids[i];
            if (selected[id]) return OOA_INVALID_ARGUMENT;
            selected.set(id);
        }
    } else if (c.object_count) {
        return OOA_INVALID_ARGUMENT;
    }
    return guarded([&]() -> ooa_status {
        std::vector<ooa::DtsUhdAdjustment> adjustments;
        if (c.required_flags & OOA_DTS_UHD_ADJUSTMENTS) {
            if (c.struct_size < OOA_END_FIELD(ooa_dts_config, uhd_adjustments)) return OOA_ABI_MISMATCH;
            if (!c.uhd_adjustments.count || c.uhd_adjustments.count > 224) return OOA_INVALID_ARGUMENT;
            adjustments.reserve(c.uhd_adjustments.count);
            auto status = each<ooa_dts_uhd_adjustment>(
                c.uhd_adjustments, OOA_END_FIELD(ooa_dts_uhd_adjustment, elevation_delta),
                [&](const ooa_dts_uhd_adjustment& entry) {
                    adjustments.push_back({entry.object_id, entry.gain_db, entry.azimuth_delta, entry.elevation_delta});
                    return OOA_OK;
                });
            if (status != OOA_OK) return status;
        } else if (c.uhd_adjustments.count) {
            return OOA_INVALID_ARGUMENT;
        }
        try {
            *out = new ooa_dts_reader(c, selected, adjustments);
        } catch (const std::invalid_argument&) {
            return OOA_INVALID_ARGUMENT;
        }
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}

void OOA_CALL dts_destroy(ooa_dts_reader* reader) noexcept { delete reader; }

ooa_status OOA_CALL dts_preroll(ooa_dts_reader* reader, const uint8_t* bytes, uint32_t count) noexcept {
#ifdef OOA_HAVE_DTS_STREAMS
    if (!reader || !bytes || !count) return OOA_INVALID_ARGUMENT;
    if (reader->phase != Phase::initial || reader->diagnostic.status != OOA_OK) return OOA_INVALID_STATE;
    const auto status = guarded([&]() -> ooa_status {
        if (reader->uhd) {
            ooa::DtsUhdDirectory directory;
            const auto chunk = uhd_packet({bytes, count}, 0, reader->uhd->directory, directory);
            if (chunk.status == ooa::DtsProbeStatus::error)
                return framing_error(*reader, chunk.error, chunk.byte_offset);
            const auto scene = reader->uhd->decoder.preroll(directory, reader->epoch, reader->sample);
            return scene ? OOA_OK : uhd_error(*reader, scene);
        }
#ifdef OOA_HAVE_DTS_ACE
        if (reader->ace) return process_ace(*reader, {bytes, count}, nullptr, nullptr);
#endif
        const auto pcm = reader->decode({bytes, count}, true);
#ifdef OOA_HAVE_DTS_CORE
        if (pcm.error.empty() && (reader->pending_core_aus() || reader->mix))
            return OOA_OK;
#endif
        // A scheduled standalone mute advances preroll without producing PCM.
        return pcm || (reader->standalone() && pcm.error.empty()) ? OOA_OK : channel_error(*reader, pcm);
    });
    if (status < 0 && reader->diagnostic.status == OOA_OK)
        return fail(*reader, status, OOA_STAGE_BASE, "DTS preroll failed", 0);
    return status;
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_push(ooa_dts_reader* reader, const uint8_t* bytes, uint32_t count,
                             uint32_t* consumed, ooa_frame** out) noexcept {
    if (out) *out = nullptr;
    if (consumed) *consumed = 0;
#ifdef OOA_HAVE_DTS_STREAMS
    if (!reader || !out || !consumed || !bytes || !count) return OOA_INVALID_ARGUMENT;
    return process(*reader, {bytes, count}, consumed, out);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_finish(ooa_dts_reader* reader, ooa_frame** out) noexcept {
    if (out) *out = nullptr;
#ifdef OOA_HAVE_DTS_STREAMS
    if (!reader || !out) return OOA_INVALID_ARGUMENT;
    return process(*reader, {}, nullptr, out);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_reset(ooa_dts_reader* reader, uint64_t epoch, int64_t sample, uint64_t offset) noexcept {
#ifdef OOA_HAVE_DTS_STREAMS
    if (!reader) return OOA_INVALID_ARGUMENT;
    if (reader->xll) reader->xll->reset();
#ifdef OOA_HAVE_DTS_CORE
    if (reader->automatic) reader->automatic->reset();
    if (reader->native) reader->native->reset();
    if (reader->mix) reader->mix->reset();
#endif
#ifdef OOA_HAVE_DTS_LBR
    if (reader->express) reader->express->reset();
#endif
#ifdef OOA_HAVE_DTS_ACE
    if (auto& ace = reader->ace) *ace = AceStream(ace->options, ace->flags, ace->channel_mask);
#endif
    if (reader->uhd) {
        reader->uhd->directory.reset();
        reader->uhd->decoder.reset();
    }
    reader->framer.reset();
    reader->phase = Phase::initial;
    reader->diagnostic = {};
    reader->epoch = epoch;
    reader->origin = offset;
    reader->sample = sample;
    reader->au = reader->bytes = reader->sequence = reader->core_pending_bytes = 0;
    return OOA_OK;
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_clone(const ooa_dts_reader* reader, uint64_t new_epoch, ooa_dts_reader** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
#ifdef OOA_HAVE_DTS_STREAMS
    if (!reader) return OOA_INVALID_ARGUMENT;
    if (reader->phase == Phase::draining || reader->diagnostic.status != OOA_OK) return OOA_INVALID_STATE;
    return guarded([&]() -> ooa_status {
        *out = new ooa_dts_reader(*reader, new_epoch);
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_diagnostic(const ooa_dts_reader* reader, ooa_diagnostic* out) noexcept {
#ifdef OOA_HAVE_DTS_STREAMS
    if (!reader) return OOA_INVALID_ARGUMENT;
    return output(out, reader->diagnostic);
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_uhd_find_sync(const uint8_t* data, uint32_t count, uint32_t at_end,
                                      ooa_dts_uhd_sync* out) noexcept {
    return dts_uhd_recover_sync(data, count, 0, at_end, out);
}

ooa_status OOA_CALL dts_uhd_recover_sync(const uint8_t* data, uint32_t count, uint32_t expected_offset,
                                         uint32_t at_end, ooa_dts_uhd_sync* out) noexcept {
    if (!out || (!data && count) || at_end > 1 || expected_offset > count) return OOA_INVALID_ARGUMENT;
    if (out->struct_size < OOA_END_FIELD(ooa_dts_uhd_sync, required_bytes)) return OOA_ABI_MISMATCH;
#ifdef OOA_HAVE_DTS_STREAMS
    return guarded([&]() -> ooa_status {
        const auto found = ooa::recover_dts_uhd_sync({data, count}, expected_offset, at_end != 0);
        if (found.status == ooa::DtsProbeStatus::error || found.required_bytes > UINT32_MAX)
            return OOA_LIMIT_EXCEEDED;
        ooa_dts_uhd_sync info{};
        info.offset = static_cast<uint32_t>(found.offset);
        info.required_bytes = static_cast<uint32_t>(found.required_bytes);
        info.frame_bytes = static_cast<uint32_t>(found.frame_bytes);
        info.ftoc_bytes = static_cast<uint32_t>(found.ftoc_bytes);
        info.full_channel = found.full_channel;
        info.sample_rate = found.sample_rate;
        info.sample_count = found.samples;
        info.uhd_clock = uhd_clock(found.clock_rate, found.frame_duration,
                                   found.status == ooa::DtsProbeStatus::frame_ready, found.time_code);
        const auto status = output(out, info);
        if (status != OOA_OK) return status;
        if (found.status == ooa::DtsProbeStatus::need_more) return OOA_NEED_INPUT;
        if (found.status == ooa::DtsProbeStatus::end) return OOA_END;
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL dts_frame_info(const ooa_frame* frame, ooa_dts_info* out) noexcept {
    if (!frame || !out) return OOA_INVALID_ARGUMENT;
    if (!frame->dts.access_unit_bytes) return OOA_NOT_FOUND;
    if (frame->dts.uhd_presentation_count > 1 && out->struct_size < OOA_END_FIELD(ooa_dts_info, uhd_waveform_count))
        return OOA_ABI_MISMATCH;
    if (frame->dts.uhd_scale_mask && out->struct_size < OOA_END_FIELD(ooa_dts_info, uhd_scale_codes))
        return OOA_ABI_MISMATCH;
    return output(out, frame->dts);
}
ooa_status OOA_CALL dts_ace_frame_info(const ooa_frame* frame, ooa_dts_ace_info* out) noexcept {
    if (!frame || !out) return OOA_INVALID_ARGUMENT;
    if (!frame->ace) return OOA_NOT_FOUND;
    return output(out, *frame->ace);
}
} // namespace host
