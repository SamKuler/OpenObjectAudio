// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"

#ifdef OOA_HAVE_MPEGH_FD
#include "../mpegh/fd.hpp"
#endif

struct ooa_mpegh_reader {
    ooa_diagnostic diagnostic{};
#ifdef OOA_HAVE_MPEGH_FD
    ooa_mpegh_reader(ooa::mpegh::FdDecoder::Mode mode, std::optional<ooa::mpegh::InteractionOptions> mae,
                     std::optional<unsigned> target, bool allow_22_2, bool downmix_eq, bool metadata_at_end,
                     bool active_downmix, bool separate_beds, bool bed_hoa)
        : decoder(mode, mae, target, allow_22_2, downmix_eq, metadata_at_end, active_downmix, separate_beds, bed_hoa) {}
    ooa::mpegh::FdDecoder decoder;
    std::vector<uint32_t> roles;
    std::vector<ooa_mpegh_group> groups;
    std::vector<ooa_mpegh_position_info> positions;
    std::vector<uint32_t> preset_ids;
    std::vector<ooa_mpegh_object_update> updates;
    std::vector<ooa_mpegh_object_spread> spreads;
    std::vector<uint8_t> partial;
    // The next input clock also locates errors while an earlier AU is pending.
    struct Source {
        uint64_t offset{}, unit{};
        int64_t sample{};
        uint32_t bytes{};
        uint64_t label{};
    } input;
    std::optional<Source> pending;
    uint64_t epoch{};
    bool raw{}, ended{};
#endif
};

namespace host {
namespace {
#ifdef OOA_HAVE_MPEGH_FD
using namespace ooa;

ooa_status fail(ooa_mpegh_reader& r, ooa_status status, uint32_t stage, const char* message,
                const ooa_mpegh_reader::Source* source = nullptr) noexcept {
    const auto& at = source ? *source : r.input;
    auto& d = r.diagnostic;
    d.status = status;
    d.stage = stage;
    d.message = message;
    d.epoch = r.epoch;
    d.byte_known = d.au_known = d.sample_known = 1;
    d.source_byte_offset = at.offset;
    d.access_unit = at.unit;
    d.sample = at.sample;
    return status;
}

ooa_status decode_status(std::string_view error) noexcept {
    return error.starts_with("unsupported ") ? OOA_UNSUPPORTED : OOA_CORRUPT;
}

// Borrow complete packets. For a split header the probe asks for the next
// byte, then for the exact payload end. Never reserve a declared length.
MhasResult inspect(ooa_mpegh_reader& r, std::span<const uint8_t> bytes, uint32_t& used) {
    if (r.partial.empty()) {
        const auto info = probe_mhas_packet(bytes);
        if (info.status == MhasStatus::need_input) r.partial.assign(bytes.begin(), bytes.end());
        used = static_cast<uint32_t>(info.status == MhasStatus::need_input ? bytes.size() : info.consumed_bytes);
        return info;
    }
    for (;;) {
        const auto info = probe_mhas_packet(r.partial);
        if (info.status != MhasStatus::need_input || bytes.empty()) return info;
        const auto take = std::min(info.required_bytes - r.partial.size(), bytes.size());
        r.partial.insert(r.partial.end(), bytes.begin(), bytes.begin() + take);
        bytes = bytes.subspan(take);
        used += static_cast<uint32_t>(take);
    }
}

ooa_status deliver(ooa_mpegh_reader& r, const mpegh::FdResult& result,
                   const ooa_mpegh_reader::Source& source, ooa_mpegh_block* out) {
    ooa_mpegh_block block{};
    block.epoch = r.epoch;
    block.access_unit = source.unit;
    block.source_byte_offset = source.offset;
    block.start_sample = source.sample;
    block.sample_rate = 48000;
    block.channels = r.decoder.channels();
    block.cicp_layout = r.decoder.cicp_layout();
    block.bed_group_start_mask = r.decoder.bed_group_start_mask();
    block.object_count = r.decoder.object_count();
    if (r.decoder.accepts_hoa()) {
        block.hoa_order = r.decoder.hoa_order();
        block.hoa_normalization = OOA_HOA_N3D;
    }
    r.roles.resize(r.decoder.speakers().size());
    std::ranges::transform(r.decoder.speakers(), r.roles.begin(),
                           [](SpeakerRole role) { return static_cast<uint32_t>(role); });
    if (!r.roles.empty()) {
        block.cicp_speakers = r.decoder.cicp_speakers().data();
        block.speaker_roles = r.roles.data();
    }
    const auto updates = r.decoder.object_updates();
    if (!updates.empty()) {
        const auto point = [](const mpegh::ObjectPoint& p) {
            return ooa_mpegh_object_point{p.azimuth, p.elevation, p.radius, p.gain};
        };
        r.updates.resize(updates.size());
        std::ranges::transform(updates, r.updates.begin(), [&](const auto& ramp) {
            return ooa_mpegh_object_update{ramp.signal, ramp.begin, ramp.end, point(ramp.first), point(ramp.last)};
        });
        block.object_update_count = static_cast<uint32_t>(r.updates.size());
        block.object_updates = r.updates.data();
        if (r.decoder.accepts_spread()) {
            const auto extent = [](const mpegh::ObjectSpread& s) {
                return ooa_extent{s.width, s.height, s.depth};
            };
            r.spreads.resize(updates.size());
            std::ranges::transform(updates, r.spreads.begin(), [&](const auto& ramp) {
                return ooa_mpegh_object_spread{extent(ramp.first.spread), extent(ramp.last.spread)};
            });
            block.uniform_spread = r.decoder.uniform_spread();
            if (r.decoder.mode() == mpegh::FdDecoder::Mode::group_spread)
                block.uniform_spread_mask = r.decoder.uniform_spread_mask();
            block.object_spreads = r.spreads.data();
        }
    }
    block.frames = static_cast<uint32_t>(result.pcm.size() / block.channels);
    block.pcm = result.pcm.empty() ? nullptr : result.pcm.data();
    block.source_bytes = source.bytes;
    block.label = source.label;
    block.independent = result.independent;
    block.preroll_count = result.preroll_count;
    block.trim_start = result.trim_start;
    block.trim_end = result.trim_end;
    return output(out, block);
}

ooa_status next(ooa_mpegh_reader& r, std::span<const uint8_t> bytes, uint32_t& used, ooa_mpegh_block* out) {
    MhasResult info{};
    if (r.raw) {
        if (bytes.size() > (64u << 20))
            return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_INPUT, "MPEG-H sample exceeds 64 MiB");
        used = static_cast<uint32_t>(bytes.size());
    } else {
        info = inspect(r, bytes, used);
        if (info.status == MhasStatus::need_input) return OOA_NEED_INPUT;
        if (info.status == MhasStatus::error) return fail(r, OOA_CORRUPT, OOA_STAGE_FRAMING, info.error.data());
    }
    const auto length = r.raw ? used : static_cast<uint32_t>(info.consumed_bytes);
    if (length > UINT64_MAX - r.input.offset)
        return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_INPUT, "MPEG-H byte clock overflow");
    const auto result = r.raw ? r.decoder.decode(bytes) : r.decoder.push(info.packet, r.input.offset);
    if (!result.error.empty()) return fail(r, decode_status(result.error), OOA_STAGE_BASE, result.error.data());

    ooa_status status = OOA_NEED_INPUT;
    if (result.input_frames) {
        auto& source = r.input;
        if (source.sample > INT64_MAX - *result.input_frames)
            return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_TIMELINE, "MPEG-H sample clock overflow");
        source.bytes = length;
        source.label = info.packet.label;
        if (result.ready)
            status = deliver(r, result, r.pending ? *r.pending : source, out);
        // An AU can yield no output yet, or release its predecessor. A fully
        // trimmed AU still has a source range and advances the AU number.
        if (!result.ready || r.pending) r.pending = source;
        source.sample += *result.input_frames;
        ++source.unit;
    }
    r.input.offset += length;
    r.partial.clear();
    return status;
}
#endif

ooa_status validate(ooa_mpegh_reader* reader, ooa_mpegh_block* out) noexcept {
    if (!reader || !out) return OOA_INVALID_ARGUMENT;
    if (out->struct_size < OOA_END_FIELD(ooa_mpegh_block, pcm)) return OOA_ABI_MISMATCH;
#ifdef OOA_HAVE_MPEGH_FD
    using Mode = mpegh::FdDecoder::Mode;
    const auto mode = reader->decoder.mode();
    if ((reader->decoder.separate_beds() && out->struct_size < OOA_END_FIELD(ooa_mpegh_block, bed_group_start_mask)) ||
        (mode == Mode::bed && out->struct_size < OOA_END_FIELD(ooa_mpegh_block, speaker_roles)) ||
        (mode == Mode::objects && out->struct_size < OOA_END_FIELD(ooa_mpegh_block, object_updates)) ||
        (mode == Mode::spread && out->struct_size < OOA_END_FIELD(ooa_mpegh_block, object_spreads)) ||
        (mode == Mode::group_spread && out->struct_size < OOA_END_FIELD(ooa_mpegh_block, uniform_spread_mask)) ||
        (reader->decoder.accepts_hoa() && out->struct_size < OOA_END_FIELD(ooa_mpegh_block, hoa_normalization)))
        return OOA_ABI_MISMATCH;
#endif
    return reader->diagnostic.status;
}
} // namespace

ooa_status OOA_CALL mpegh_create(const ooa_mpegh_config* config, ooa_mpegh_reader** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    ooa_mpegh_config c{};
    if (const auto s = input(config, c, OOA_END_FIELD(ooa_mpegh_config, input_mode)); s != OOA_OK) return s;
    constexpr uint32_t spread_flags = OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_SPREAD;
    constexpr uint32_t group_spread_flags = spread_flags | OOA_MPEGH_FD_GROUP_SPREAD;
    constexpr uint32_t hoa_flags = OOA_MPEGH_FD_HOA | OOA_MPEGH_FD_HOA_HIGHER;
    constexpr uint32_t hoa_options = hoa_flags | OOA_MPEGH_FD_HOA_DIRECTIONS | OOA_MPEGH_FD_HOA_VECTORS;
    if (c.required_flags == OOA_MPEGH_FD_SPREAD) return OOA_INVALID_ARGUMENT;
    const bool mae = c.required_flags & OOA_MPEGH_FD_MAE;
    const bool positions = c.required_flags & OOA_MPEGH_FD_MAE_POSITION;
    const bool downmix = c.required_flags & OOA_MPEGH_FD_MAE_DOWNMIX;
    const bool matrix = c.required_flags & OOA_MPEGH_FD_BED_DOWNMIX;
    const bool downmix_eq = c.required_flags & OOA_MPEGH_FD_DOWNMIX_EQ;
    const bool active_downmix = c.required_flags & OOA_MPEGH_FD_ACTIVE_DOWNMIX;
    constexpr uint32_t matrix_options = OOA_MPEGH_FD_DOWNMIX_EQ | OOA_MPEGH_FD_ACTIVE_DOWNMIX |
                                        OOA_MPEGH_FD_MAE | OOA_MPEGH_FD_MAE_DOWNMIX;
    const bool allow_22_2 = c.required_flags & OOA_MPEGH_FD_BED_22_2;
    const bool separate_beds = c.required_flags & OOA_MPEGH_FD_BED_GROUPS;
    const bool metadata_at_end = c.required_flags & OOA_MPEGH_FD_METADATA_AT_END;
    if ((positions || downmix) && !mae) return OOA_UNSUPPORTED;
    if (metadata_at_end && !(c.required_flags & (OOA_MPEGH_FD_OBJECTS | OOA_MPEGH_FD_HOA)))
        return OOA_UNSUPPORTED;
    if (allow_22_2 && (c.required_flags & ~uint32_t{OOA_MPEGH_FD_BED_GROUPS}) !=
                         (OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_22_2)) return OOA_UNSUPPORTED;
    if (matrix || downmix_eq || active_downmix) {
        if ((c.required_flags & ~matrix_options) !=
            (OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_DOWNMIX)) return OOA_UNSUPPORTED;
        if (c.struct_size < OOA_END_FIELD(ooa_mpegh_config, downmix_layout)) return OOA_ABI_MISMATCH;
        if (!c.downmix_layout || c.downmix_layout > 63) return OOA_INVALID_ARGUMENT;
    }
    auto flags = c.required_flags & ~uint32_t{OOA_MPEGH_FD_MAE_POSITION | OOA_MPEGH_FD_BED_DOWNMIX |
                                              OOA_MPEGH_FD_BED_22_2 | matrix_options |
                                              OOA_MPEGH_FD_METADATA_AT_END | OOA_MPEGH_FD_BED_GROUPS};
    const bool bed_hoa = (flags & OOA_MPEGH_FD_HOA) && (flags & OOA_MPEGH_FD_BED);
    const bool directions = flags & OOA_MPEGH_FD_HOA_DIRECTIONS;
    if (flags & hoa_options) {
        const uint32_t bed_options = bed_hoa ? OOA_MPEGH_FD_BED | OOA_MPEGH_FD_BED_GROUPS : 0u;
        if (c.required_flags & ~(hoa_options | OOA_MPEGH_FD_METADATA_AT_END | bed_options)) return OOA_UNSUPPORTED;
        flags &= ~bed_options;
        if (flags != OOA_MPEGH_FD_HOA && (flags & hoa_flags) != hoa_flags) return OOA_INVALID_ARGUMENT;
#ifndef OOA_HAVE_MPEGH_HOA_DIRECTIONS
        if (directions) return OOA_UNSUPPORTED;
#endif
    } else if ((mae || separate_beds || flags) && flags != OOA_MPEGH_FD_BED && flags != OOA_MPEGH_FD_OBJECTS &&
               flags != spread_flags && flags != group_spread_flags)
        return OOA_UNSUPPORTED;
    if (positions && !(flags & OOA_MPEGH_FD_OBJECTS)) return OOA_UNSUPPORTED;
    if (downmix) {
        if (c.struct_size < OOA_END_FIELD(ooa_mpegh_config, downmix_id)) return OOA_ABI_MISMATCH;
        if (c.downmix_id > 127) return OOA_INVALID_ARGUMENT;
    }
    if (c.input_mode == OOA_ACCESS_UNIT) {
        if (c.struct_size < OOA_END_FIELD(ooa_mpegh_config, raw_config_bytes)) return OOA_ABI_MISMATCH;
        if (!c.raw_config || !c.raw_config_bytes) return OOA_INVALID_ARGUMENT;
        if (c.raw_config_bytes > UINT16_MAX) return OOA_LIMIT_EXCEEDED;
    } else if (c.input_mode != OOA_BYTE_STREAM || c.raw_config || c.raw_config_bytes) {
        return OOA_INVALID_ARGUMENT;
    }
#ifdef OOA_HAVE_MPEGH_FD
    return guarded([&]() -> ooa_status {
        using Mode = ooa::mpegh::FdDecoder::Mode;
        const bool vectors = flags & OOA_MPEGH_FD_HOA_VECTORS;
        const auto mode = directions && vectors ? Mode::hoa_directions_vectors
                        : vectors ? Mode::hoa_vectors
                        : directions ? Mode::hoa_directions
                        : flags == hoa_flags ? Mode::hoa
                        : flags == OOA_MPEGH_FD_HOA ? Mode::hoa_first_order
                        : flags == group_spread_flags ? Mode::group_spread
                        : flags == spread_flags ? Mode::spread
                        : flags == OOA_MPEGH_FD_OBJECTS ? Mode::objects
                        : flags == OOA_MPEGH_FD_BED ? Mode::bed : Mode::stereo;
        std::optional<mpegh::InteractionOptions> options;
        if (mae) {
            options.emplace().positions = positions;
            if (downmix) options->downmix_id = c.downmix_id;
        }
        const auto target = matrix ? std::optional<unsigned>{c.downmix_layout} : std::nullopt;
        auto reader = std::make_unique<ooa_mpegh_reader>(mode, options, target, allow_22_2, downmix_eq,
                                                        metadata_at_end, active_downmix, separate_beds, bed_hoa);
        reader->epoch = c.epoch;
        reader->raw = c.input_mode == OOA_ACCESS_UNIT;
        if (reader->raw) {
            const auto error = reader->decoder.configure({c.raw_config, c.raw_config_bytes});
            if (!error.empty()) return decode_status(error);
        }
        *out = reader.release();
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}

void OOA_CALL mpegh_destroy(ooa_mpegh_reader* reader) noexcept { delete reader; }

ooa_status OOA_CALL mpegh_push(ooa_mpegh_reader* reader, const uint8_t* bytes, uint32_t count,
                               uint32_t* consumed, ooa_mpegh_block* out) noexcept {
    if (!consumed) return OOA_INVALID_ARGUMENT;
    *consumed = 0;
    if (count && !bytes) return OOA_INVALID_ARGUMENT;
    if (const auto s = validate(reader, out); s != OOA_OK) return s;
#ifdef OOA_HAVE_MPEGH_FD
    auto& r = *reader;
    if (r.ended) return OOA_INVALID_STATE;
    if (r.raw && !count) return OOA_INVALID_ARGUMENT;
    uint32_t used = 0;
    const auto status = guarded([&] { return next(r, {bytes, count}, used, out); });
    if (status < OOA_OK && r.diagnostic.status == OOA_OK)
        return fail(r, status, OOA_STAGE_HOST_DELIVERY, "MPEG-H worker failure");
    if (status >= OOA_OK) *consumed = used;
    return status;
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL mpegh_finish(ooa_mpegh_reader* reader, ooa_mpegh_block* out) noexcept {
    if (const auto s = validate(reader, out); s != OOA_OK) return s;
#ifdef OOA_HAVE_MPEGH_FD
    auto& r = *reader;
    if (r.ended) return OOA_END;
    if (!r.partial.empty())
        return fail(r, OOA_TRUNCATED, OOA_STAGE_FRAMING, probe_mhas_packet(r.partial, true).error.data());
    if (const auto error = r.decoder.finish(); !error.empty())
        return fail(r, OOA_TRUNCATED, OOA_STAGE_BASE, error.data());
    r.ended = true;
    if (!r.pending) return OOA_END;
    const auto status = guarded([&] { return deliver(r, r.decoder.drain(), *r.pending, out); });
    if (status < OOA_OK)
        return fail(r, status, OOA_STAGE_HOST_DELIVERY, "MPEG-H drain failure", &*r.pending);
    r.pending.reset();
    return status;
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL mpegh_reset(ooa_mpegh_reader* reader, uint64_t epoch) noexcept {
    if (!reader) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_MPEGH_FD
    reader->decoder.reset();
    reader->partial.clear();
    reader->epoch = epoch;
    reader->input = {};
    reader->pending.reset();
    reader->ended = false;
    reader->diagnostic = {};
    return OOA_OK;
#else
    (void)epoch;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL mpegh_interaction(ooa_mpegh_reader* reader, ooa_mpegh_interaction* out) noexcept {
    if (!reader || !out) return OOA_INVALID_ARGUMENT;
    if (out->struct_size < OOA_END_FIELD(ooa_mpegh_interaction, preset_ids)) return OOA_ABI_MISMATCH;
#ifdef OOA_HAVE_MPEGH_FD
    const auto& options = reader->decoder.interaction_options();
    if (!options) return OOA_INVALID_STATE;
    if ((options->positions && out->struct_size < OOA_END_FIELD(ooa_mpegh_interaction, positions)) ||
        (options->downmix_id && out->struct_size < OOA_END_FIELD(ooa_mpegh_interaction, downmix_id)))
        return OOA_ABI_MISMATCH;
    if (reader->diagnostic.status != OOA_OK) return reader->diagnostic.status;
    const auto* interaction = reader->decoder.interaction();
    if (!interaction) return OOA_NEED_INPUT;
    return guarded([&]() -> ooa_status {
        const auto& scene = interaction->scene();
        const auto states = interaction->states();
        reader->groups.resize(states.size());
        if (options->positions) reader->positions.resize(states.size());
        for (std::size_t i = 0; i < states.size(); ++i) {
            const auto& group = scene.groups[i];
            const auto& state = states[i];
            uint32_t mask{};
            for (auto index : group.members) mask |= uint32_t{1} << index;
            reader->groups[i] = {group.id, state.switch_id.value_or(OOA_MPEGH_NONE), mask, state.on, state.selected,
                                 state.allow_on_off, state.allow_member, state.allow_gain,
                                 state.gain_db, state.min_gain_db, state.max_gain_db};
            if (options->positions) {
                const auto offset = [](const mpegh::PositionOffset& v) {
                    return ooa_mpegh_offset{v.azimuth, v.elevation, v.distance_factor};
                };
                reader->positions[i] = {state.allow_position, offset(state.position),
                                        offset(state.minimum), offset(state.maximum)};
            }
        }
        reader->preset_ids.resize(scene.presets.size());
        std::ranges::transform(scene.presets, reader->preset_ids.begin(), &MpeghPreset::id);
        ooa_mpegh_interaction view{};
        view.scene_id = scene.id.value_or(OOA_MPEGH_NONE);
        view.preset_id = interaction->preset_id().value_or(OOA_MPEGH_NONE);
        view.group_count = static_cast<uint32_t>(states.size());
        view.preset_count = static_cast<uint32_t>(scene.presets.size());
        view.groups = reader->groups.data();
        view.preset_ids = view.preset_count ? reader->preset_ids.data() : nullptr;
        view.downmix_id = options->downmix_id.value_or(OOA_MPEGH_NONE);
        if (options->positions) view.positions = reader->positions.data();
        return output(out, view);
    });
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL mpegh_select(ooa_mpegh_reader* reader, const ooa_mpegh_selection* selection) noexcept {
    if (!reader) return OOA_INVALID_ARGUMENT;
    ooa_mpegh_selection request{};
    if (const auto s = input(selection, request, OOA_END_FIELD(ooa_mpegh_selection, controls)); s != OOA_OK) return s;
    if (request.required_flags) return OOA_UNSUPPORTED;
    if (request.control_count && !request.controls) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_MPEGH_FD
    const auto& options = reader->decoder.interaction_options();
    if (!options || reader->ended) return OOA_INVALID_STATE;
    if (reader->diagnostic.status != OOA_OK) return reader->diagnostic.status;
    auto* interaction = reader->decoder.interaction();
    if (!interaction) return OOA_NEED_INPUT;
    if (request.control_count > interaction->states().size()) return OOA_INVALID_ARGUMENT;
    return guarded([&]() -> ooa_status {
        std::vector<mpegh::InteractionControl> controls(request.control_count);
        for (std::size_t i = 0; i < controls.size(); ++i) {
            const auto& c = request.controls[i];
            if (c.fields & ~(OOA_MPEGH_SET_ON | OOA_MPEGH_SET_MEMBER | OOA_MPEGH_SET_GAIN | OOA_MPEGH_SET_POSITION))
                return OOA_UNSUPPORTED;
            if (c.switch_group > 1 || ((c.fields & OOA_MPEGH_SET_ON) && c.on > 1)) return OOA_INVALID_ARGUMENT;
            auto& target = controls[i];
            target.id = c.id;
            target.switch_group = c.switch_group;
            if (c.fields & OOA_MPEGH_SET_ON) target.on = c.on;
            if (c.fields & OOA_MPEGH_SET_MEMBER) target.member = c.member;
            if (c.fields & OOA_MPEGH_SET_GAIN) target.gain_db = c.gain_db;
            if (c.fields & OOA_MPEGH_SET_POSITION) {
                if (!options->positions) return OOA_UNSUPPORTED;
                if (request.struct_size < OOA_END_FIELD(ooa_mpegh_selection, positions)) return OOA_ABI_MISMATCH;
                if (!request.positions) return OOA_INVALID_ARGUMENT;
                const auto& p = request.positions[i];
                target.position = mpegh::PositionOffset{p.azimuth, p.elevation, p.distance_factor};
            }
        }
        std::optional<unsigned> preset;
        if (request.preset_id != OOA_MPEGH_NONE) preset = request.preset_id;
        const auto error = interaction->select(preset, controls);
        if (error.empty()) return OOA_OK;
        return error.starts_with("unsupported ") ? OOA_UNSUPPORTED : OOA_INVALID_ARGUMENT;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL mpegh_diagnostic(const ooa_mpegh_reader* reader, ooa_diagnostic* out) noexcept {
    if (!reader) return OOA_INVALID_ARGUMENT;
    return output(out, reader->diagnostic);
}
} // namespace host
