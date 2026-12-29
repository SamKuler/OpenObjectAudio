// SPDX-License-Identifier: Apache-2.0
#include "internal.hpp"
#include "../ac4/screen.hpp"
#include "../ac4/snap.hpp"
#include "../oamd_trim.hpp"

#include <bit>
#include <cmath>
#include <deque>
#include <utility>
#include <vector>

#ifdef OOA_HAVE_AC4_ASF
#include "../ac4/asf_decoder.hpp"
#include "../ac4/pcm.hpp"
#include "../ac4/presentation.hpp"
#include "../renderers/allocentric.hpp"
#include "../renderers/speaker_label.hpp"
#include <algorithm>
#include <array>
#endif

namespace {
ooa::ac4::PlaybackScreen playback_screen(const ooa_ac4_screen& screen) noexcept {
    return {screen.origin_x, screen.origin_z, screen.width_ratio, screen.height_ratio};
}
} // namespace

struct ooa_ac4_reader {
    ooa_ac4_config config{};
    struct Layout {
        ooa::detail::TrimLayout counts;
        std::vector<ooa::ac4::SnapSpeaker> grid;
    };
    std::optional<Layout> trim_layout;
    ooa_diagnostic diagnostic{};
#ifdef OOA_HAVE_AC4_ASF
    ooa::ac4::AsfDecoder decoder;
    std::vector<uint8_t> partial;
    // A block and its parallel arrays travel together through the playback queue.
    struct Storage {
        std::vector<float> samples;
        std::vector<ooa_ac4_object_update> updates;
        std::vector<ooa_ac4_zone> zones;
        std::vector<double> divergence;
        std::vector<ooa_ac4_width> widths;
        std::vector<ooa_ac4_anchor> anchors;
        std::vector<ooa_slot> slots;
    } storage;
    struct Pending {
        ooa_ac4_block block;
        std::vector<ooa::ac4::ObjectUpdate> updates;
        std::vector<ooa::OamdSlot> slots;
    };
    std::vector<Pending> pending;
    ooa_ac4_block source{}; // First transmission identity, before codec lookahead.
    uint64_t offset{}, units{};
    int64_t position{};
    bool ended{};
#endif

    void configure(ooa_ac4_config c) noexcept {
        config = c;
#ifdef OOA_HAVE_AC4_ASF
        decoder.set_allow_hfr((c.required_flags & OOA_AC4_HFR) != 0);
        decoder.set_bind_zones((c.required_flags & OOA_AC4_BIND_ZONES) != 0);
        decoder.set_bind_divergence((c.required_flags & OOA_AC4_BIND_DIVERGENCE) != 0);
        decoder.set_bind_width((c.required_flags & OOA_AC4_BIND_WIDTH) != 0);
        decoder.set_bind_anchors((c.required_flags & OOA_AC4_BIND_ANCHORS) != 0);
        if (trim_layout) {
            ooa::ac4::TrimTarget target{trim_layout->counts, trim_layout->grid, {}};
            if (c.required_flags & OOA_AC4_OAMD_SCREEN_TRIM) target.screen = playback_screen(c.trim_screen);
            decoder.set_trim_target(target, (c.required_flags & OOA_AC4_AJOC_ADAPTIVE_CORE) != 0);
        }
        decoder.set_allow_distributed_beds((c.required_flags & OOA_AC4_ALLOW_DISTRIBUTED_BEDS) != 0);
        decoder.set_allow_direct_lfe((c.required_flags & OOA_AC4_DIRECT_LFE) != 0);
        decoder.set_allow_direct_dual_lfe((c.required_flags & OOA_AC4_DIRECT_DUAL_LFE) != 0);
        decoder.set_allow_wide_objects((c.required_flags & OOA_AC4_WIDE_OBJECTS) != 0);
#endif
    }
};

struct ooa_ac4_playback {
#ifdef OOA_HAVE_AC4_ASF
    // Moving the reader's vectors keeps the addresses in the block valid.
    // A program may run ahead while another is assembling fragments or
    // priming its filter bank. Only the previous interval stays borrowed.
    struct Ready {
        ooa_ac4_block block;
        ooa_ac4_reader::Storage storage;
    };
    struct Program {
        std::unique_ptr<ooa_ac4_reader> reader;
        std::deque<Ready> ready;
        unsigned borrowed{};

        void save(ooa_ac4_block block) {
            ready.push_back({block, std::move(reader->storage)});
        }
    };
    std::vector<Program> programs;
    std::vector<ooa_ac4_block> views;
    uint32_t selected{};
    bool draining{}, ended{};
#endif
    ooa_diagnostic diagnostic{};
};

namespace host {
namespace {
constexpr uint32_t selector_flags = OOA_AC4_PRESENTATION_INDEX | OOA_AC4_PRESENTATION_ID;
constexpr uint32_t width_flags = OOA_AC4_ASF_MULTICHANNEL | OOA_AC4_ASF_SEVEN_CHANNELS;
constexpr uint32_t channel_flags = width_flags | OOA_AC4_GROUPED_CHANNELS;
constexpr uint32_t direct_options = OOA_AC4_BIND_OAMD | OOA_AC4_DIRECT_QMF |
                                    OOA_AC4_DIRECT_LFE | OOA_AC4_DIRECT_BIND_SLOTS | OOA_AC4_DIRECT_DUAL_LFE;
constexpr uint32_t slot_options = OOA_AC4_AJOC_BIND_SLOTS | OOA_AC4_DIRECT_BIND_SLOTS;
constexpr uint32_t spatial_options = OOA_AC4_ALLOW_DISTRIBUTED_BEDS | OOA_AC4_WIDE_OBJECTS |
                                     OOA_AC4_BIND_ZONES | OOA_AC4_BIND_DIVERGENCE |
                                     OOA_AC4_BIND_WIDTH | OOA_AC4_BIND_ANCHORS | OOA_AC4_OAMD_LAYOUT_TRIM |
                                     OOA_AC4_OAMD_SCREEN_TRIM;
constexpr uint32_t ajoc_full = OOA_AC4_AJOC_OBJECTS | OOA_AC4_AJOC_WET | OOA_AC4_AJOC_ADAPTIVE;
constexpr uint32_t ajoc_objects = ajoc_full | OOA_AC4_AJOC_ADAPTIVE_CORE | OOA_AC4_AJOC_MAIN;
constexpr uint32_t ajoc_options = OOA_AC4_AJOC_RATES | OOA_AC4_AJOC_QIN_ORDER | OOA_AC4_AJOC_BIND_SLOTS;
constexpr uint32_t ajoc_flags = OOA_AC4_AJOC_CORE | ajoc_objects;

#ifdef OOA_HAVE_AC4_ASF
using namespace ooa;

// U±045 and U±135 are shared by system J and the extended rooms.
bool system_j_heights(uint32_t layout) {
    return layout == OOA_7_1_4 || layout == OOA_7_1_6 || layout == OOA_9_1_4 || layout == OOA_9_1_6;
}

// TS 103 190-2 tables 104 and A.29. In stereo all seven codes
// retain L/R. The OOA 9.1.X extensions use system H's wide pair.
bool eligible(uint32_t layout, SpeakerRole role, const ooa_ac4_zone& zone) {
    using enum SpeakerRole;
    if (role == lfe) return false;
    if (layout == OOA_STEREO) return true;
    const bool front_top = role == top_front_left || role == top_front_right;
    const bool height = front_top || role == top_side_left || role == top_side_right ||
                        role == top_rear_left || role == top_rear_right;
    if (height && !zone.elevation) return false;
    const bool back = role == surround_left || role == surround_right || role == rear_left || role == rear_right;
    const bool side = role == side_left || role == side_right;
    const bool screen = role == centre || role == front_left || role == front_right;
    switch (zone.zone_mask) {
    case OOA_ZONE_EXCLUDE_BACK: return !back;
    case OOA_ZONE_EXCLUDE_SIDE: return !side;
    case OOA_ZONE_CENTRE_AND_BACK: return back || role == centre;
    case OOA_ZONE_SCREEN_ONLY: return screen;
    case OOA_ZONE_SURROUND_ONLY: return side || back;
    case OOA_AC4_ZONE_PROSCENIUM_ONLY:
        return screen || role == wide_left || role == wide_right ||
               (front_top && system_j_heights(layout));
    default: return true;
    }
}

// Trim and panning resolve snap in the same allocentric grid. The
// reader prepares it once, before the first audio frame arrives.
void snap_grid(uint32_t layout, const SpeakerLayout& speakers, std::span<ac4::SnapSpeaker> grid) {
    detail::AllocentricPanner panner;
    const auto system_j = system_j_heights(layout);
    for (std::size_t i = 0; i < speakers.size(); ++i) {
        const auto role = speakers[i].role;
        if (role == SpeakerRole::lfe) continue;
        const auto p = panner.add(i, detail::speaker_label(role, system_j));
        unsigned zones = 0;
        for (unsigned mask = 0; mask <= OOA_AC4_ZONE_PROSCENIUM_ONLY; ++mask)
            if (eligible(layout, role, {mask, 1, 1})) zones |= 1u << mask;
        grid[i] = {p.x, p.y, p.z, zones};
    }
}

ooa_status fail(ooa_ac4_reader& r, ooa_status status, uint32_t stage, const char* message,
                const ooa_ac4_block* source = nullptr) {
    auto& d = r.diagnostic;
    d.status = status;
    d.stage = stage;
    d.message = message;
    d.epoch = r.config.epoch;
    d.byte_known = d.au_known = 1;
    d.source_byte_offset = source ? source->source_byte_offset : r.offset;
    d.access_unit = source ? source->access_unit : r.units;
    return status;
}

// Probe in place for complete AUs. Copy just the unfinished sync frame,
// stopping at its declared end even when the chunk contains a second AU.
Ac4Inspection inspect(ooa_ac4_reader& r, std::span<const uint8_t> bytes, uint32_t& used) {
    if (r.config.input_mode == OOA_ACCESS_UNIT) {
        used = static_cast<uint32_t>(bytes.size());
        return inspect_ac4_sample(bytes);
    }
    if (r.partial.empty()) {
        auto info = inspect_ac4_frame(bytes);
        used = static_cast<uint32_t>(info.status == Ac4Status::need_input ? bytes.size() : info.consumed_bytes);
        if (info.status == Ac4Status::need_input) r.partial.assign(bytes.begin(), bytes.end());
        return info;
    }
    for (;;) {
        auto info = inspect_ac4_frame(r.partial);
        if (info.status != Ac4Status::need_input || bytes.empty()) return info;
        const auto take = std::min(info.required_bytes - r.partial.size(), bytes.size());
        r.partial.insert(r.partial.end(), bytes.begin(), bytes.begin() + take);
        bytes = bytes.subspan(take);
        used += static_cast<uint32_t>(take);
    }
}

ooa_status deliver(ooa_ac4_reader& r, ooa_ac4_block block,
                   std::span<const ac4::ObjectUpdate> updates, std::span<const OamdSlot> slots,
                   ooa_ac4_block* out) {
    block.frames = static_cast<uint32_t>(r.storage.samples.size() / block.channels);
    if (r.position > INT64_MAX - block.frames)
        return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_TIMELINE, "AC-4 sample clock overflow", &block);
    block.start_sample = r.position;
    block.pcm = r.storage.samples.data();
    if (!slots.empty()) {
        r.storage.slots.resize(slots.size());
        std::ranges::transform(slots, r.storage.slots.begin(), slot_identity);
        block.slots = r.storage.slots.data();
    }
    const auto copy_values = [&](auto& values, auto extract) {
        values.clear();
        values.reserve(updates.size());
        for (const auto& u : updates) values.push_back(extract(u));
        return values.empty() ? nullptr : values.data();
    };
    const auto flags = r.config.required_flags;
    block.object_update_count = static_cast<uint32_t>(updates.size());
    block.object_updates = copy_values(r.storage.updates, [](const auto& u) {
        return ooa_ac4_object_update{u.signal_index, u.sample_offset, u.ramp_samples, u.active,
                                     u.gain, u.priority, u.x, u.y, u.z};
    });
    if (flags & OOA_AC4_BIND_ZONES)
        block.object_zones = copy_values(r.storage.zones, [](const auto& u) {
            return ooa_ac4_zone{u.zone_mask, u.elevation, u.snap};
        });
    if (flags & OOA_AC4_BIND_DIVERGENCE)
        block.object_divergence = copy_values(r.storage.divergence, [](const auto& u) { return u.divergence; });
    if (flags & OOA_AC4_BIND_WIDTH)
        block.object_widths = copy_values(r.storage.widths, [](const auto& u) {
            return ooa_ac4_width{u.width[0], u.width[1], u.width[2]};
        });
    if (flags & OOA_AC4_BIND_ANCHORS)
        block.object_anchors = copy_values(r.storage.anchors, [](const auto& u) {
            return ooa_ac4_anchor{u.screen_factor, u.depth_exponent, u.distance_factor};
        });
    r.position += block.frames;
    return output(out, block);
}

ac4::AsfDecoder::Result decode_au(ooa_ac4_reader& r, const ac4::AsfDecoder::Input& input) {
    const auto flags = r.config.required_flags;
    if (flags & OOA_AC4_AJOC_CORE) return r.decoder.decode_ajoc_core(input);
#ifdef OOA_HAVE_AC4_AJOC
    if (flags & OOA_AC4_AJOC_MAIN) return r.decoder.decode_main(input, (flags & OOA_AC4_GROUPED_CHANNELS) != 0);
    if (flags & OOA_AC4_AJOC_ADAPTIVE_CORE)
        return r.decoder.decode_ajoc_adaptive_core(input, (flags & OOA_AC4_AJOC_QIN_ORDER) != 0,
                                                   (flags & OOA_AC4_AJOC_BIND_SLOTS) != 0);
    if (flags & ajoc_full) {
        // Readers predating the rates option expect a single final block.
        if (input.info.frame.frame_rate_index != 13 && !(flags & OOA_AC4_AJOC_RATES))
            return {"unsupported AC-4 A-JOC frame rate without opt-in"};
        const bool adaptive = (flags & OOA_AC4_AJOC_ADAPTIVE) != 0;
        return r.decoder.decode_ajoc_objects(input, adaptive || (flags & OOA_AC4_AJOC_WET), adaptive,
                                             (flags & OOA_AC4_AJOC_BIND_SLOTS) != 0);
    }
#endif
    if (flags & OOA_AC4_DIRECT_OBJECTS)
        return r.decoder.decode_objects(input, (flags & OOA_AC4_BIND_OAMD) != 0,
                                        (flags & OOA_AC4_DIRECT_QMF) != 0,
                                        (flags & OOA_AC4_DIRECT_BIND_SLOTS) != 0);
    if (input.program().version && !(flags & OOA_AC4_GROUPED_CHANNELS))
        return {"unsupported AC-4 grouped channels without opt-in"};
    return r.decoder.decode(input, (flags & width_flags) != 0, (flags & OOA_AC4_ASF_SEVEN_CHANNELS) != 0);
}

ooa_status deliver_pending(ooa_ac4_reader& r, ooa_ac4_block* out) {
    const auto& first = r.pending.front();
    const auto status = deliver(r, first.block, first.updates, first.slots, out);
    r.pending.erase(r.pending.begin());
    return status;
}

template<class Consume>
ooa_status transmission(ooa_ac4_reader& r, std::span<const uint8_t> bytes, uint32_t& used, Consume consume) {
    if (r.config.input_mode == OOA_ACCESS_UNIT && bytes.size() > 0xffffff)
        return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_INPUT, "AC-4 sample exceeds 24-bit frame length");
    const auto info = inspect(r, bytes, used);
    if (info.status == Ac4Status::need_input) return OOA_NEED_INPUT;
    if (info.status == Ac4Status::error) {
        const auto status = info.error.starts_with("unsupported ") ? OOA_UNSUPPORTED : OOA_CORRUPT;
        return fail(r, status, OOA_STAGE_FRAMING, info.error.data());
    }
    if (info.consumed_bytes > UINT64_MAX - r.offset)
        return fail(r, OOA_LIMIT_EXCEEDED, OOA_STAGE_INPUT, "AC-4 byte clock overflow");
    const auto au = r.partial.empty() ? bytes.first(info.consumed_bytes) : std::span<const uint8_t>(r.partial);
    const auto status = consume(info, au);
    r.partial.clear();
    return status;
}

ooa_status decode_frame(ooa_ac4_reader& r, const Ac4Inspection& info, std::span<const uint8_t> au,
                        ooa_ac4_block* out) {
    const auto flags = r.config.required_flags;
    const auto selector = [&](unsigned flag) -> std::optional<unsigned> {
        if (flags & flag) return r.config.presentation;
        return {};
    };
    const auto selected = ac4::select_presentation(info, selector(OOA_AC4_PRESENTATION_INDEX),
                                                   selector(OOA_AC4_PRESENTATION_ID));
    if (!selected.error.empty())
        return fail(r, OOA_UNSUPPORTED, OOA_STAGE_BASE, selected.error.data());
    const ac4::AsfDecoder::Input input{info, au, selected.index, (flags & selector_flags) != 0};
    auto& block = r.source;
    if (!r.decoder.assembling()) {
        block = {};
        block.epoch = r.config.epoch;
        block.access_unit = r.units;
        block.source_byte_offset = r.offset;
        block.sample_rate = info.frame.sample_rate;
        block.frame_rate_index = info.frame.frame_rate_index;
        block.sequence_counter = info.frame.sequence_counter;
        block.independent = info.frame.iframe_global;
        block.presentation_index = selected.index;
        block.presentation_count = info.frame.presentations;
        block.presentation_id = input.program().id.value_or(0);
        block.presentation_id_present = input.program().id.has_value();
    }
    auto result = decode_au(r, input);
    if (!result.error.empty()) {
        const auto status = result.error.starts_with("unsupported ") ? OOA_UNSUPPORTED : OOA_CORRUPT;
        return fail(r, status, result.oamd_error ? OOA_STAGE_OAMD : OOA_STAGE_BASE, result.error.data(), &block);
    }

    ++r.units;
    r.offset += info.consumed_bytes;
    block.source_bytes += static_cast<uint32_t>(info.consumed_bytes);
    if (r.decoder.assembling()) return OOA_NEED_INPUT;
    block.rate_fraction = r.decoder.rate_fraction();
    block.audio_frame_rate_index = r.decoder.frame_rate_index();
    block.channels = r.decoder.channels();
    block.channel_mode = r.decoder.channel_mode();
    block.distribute_bed_channels = result.distribute_bed_channels;
    block.channel_signal_mask = r.decoder.channel_signal_mask();
    block.lookahead_access_units = (1 + r.decoder.lookahead()) * block.rate_fraction - 1;
    block.input_dialnorm_dbfs = result.input.dialnorm_dbfs;
    block.drc_present = result.input.drc;
    block.dialogue_present = result.input.dialogue;
    block.emdf_payloads = result.input.emdf_payloads;
    r.storage.samples = std::move(result.pcm);
    if (!block.lookahead_access_units) return deliver(r, block, result.updates, result.slots, out);
    // The source clock advances on input. Metadata follows the oldest
    // audible block, including during a splice or a multi-block drain.
    r.pending.push_back({block, std::move(result.updates), std::move(result.slots)});
    return r.storage.samples.empty() ? OOA_NEED_INPUT : deliver_pending(r, out);
}

ooa_status overflow(ooa_ac4_reader& r, const ac4::PcmOverflow& error) {
    return fail(r, OOA_CORRUPT, OOA_STAGE_BASE, error.message,
                error.origin == ac4::PcmOverflow::filter ? &r.pending[error.preceding].block : &r.source);
}
#endif

ooa_status advance(ooa_ac4_reader* reader, std::span<const uint8_t> bytes,
                   uint32_t* consumed, ooa_ac4_block* out) noexcept {
    if (!reader || !out) return OOA_INVALID_ARGUMENT;
    const auto flags = reader->config.required_flags;
    auto minimum = OOA_END_FIELD(ooa_ac4_block, pcm);
    constexpr uint32_t grouped_main = OOA_AC4_AJOC_MAIN | OOA_AC4_GROUPED_CHANNELS;
    if ((flags & grouped_main) == grouped_main)
        minimum = OOA_END_FIELD(ooa_ac4_block, channel_signal_mask);
    else if (flags & OOA_AC4_ALLOW_DISTRIBUTED_BEDS)
        minimum = OOA_END_FIELD(ooa_ac4_block, distribute_bed_channels);
    else if (flags & slot_options)
        minimum = OOA_END_FIELD(ooa_ac4_block, slots);
    else if (flags & OOA_AC4_BIND_ANCHORS)
        minimum = OOA_END_FIELD(ooa_ac4_block, object_anchors);
    else if (flags & OOA_AC4_BIND_WIDTH)
        minimum = OOA_END_FIELD(ooa_ac4_block, object_widths);
    else if (flags & selector_flags)
        minimum = OOA_END_FIELD(ooa_ac4_block, presentation_id_present);
    else if (flags & OOA_AC4_HFR)
        minimum = OOA_END_FIELD(ooa_ac4_block, audio_frame_rate_index);
    else if (flags & OOA_AC4_BIND_DIVERGENCE)
        minimum = OOA_END_FIELD(ooa_ac4_block, object_divergence);
    else if (flags & OOA_AC4_BIND_ZONES)
        minimum = OOA_END_FIELD(ooa_ac4_block, object_zones);
    else if (flags & (OOA_AC4_BIND_OAMD | ajoc_objects))
        minimum = OOA_END_FIELD(ooa_ac4_block, object_updates);
    else if (flags & (OOA_AC4_ASF_SEVEN_CHANNELS | OOA_AC4_DIRECT_OBJECTS | OOA_AC4_AJOC_CORE))
        minimum = OOA_END_FIELD(ooa_ac4_block, channel_mode);
    if (out->struct_size < minimum) return OOA_ABI_MISMATCH;
#ifdef OOA_HAVE_AC4_ASF
    auto& r = *reader;
    if (r.diagnostic.status != OOA_OK) return r.diagnostic.status;
    if (r.ended && consumed) return OOA_INVALID_STATE;
    uint32_t used = 0;
    const auto status = guarded([&]() -> ooa_status {
        try {
            if (consumed) return transmission(r, bytes, used, [&](const auto& info, auto au) {
                return decode_frame(r, info, au, out);
            });
            if (!r.partial.empty()) return fail(r, OOA_TRUNCATED, OOA_STAGE_FRAMING, "truncated AC-4 sync frame");
            if (r.decoder.assembling())
                return fail(r, OOA_TRUNCATED, OOA_STAGE_FRAMING, "truncated AC-4 audio fragment sequence", &r.source);
            r.ended = true;
            if (r.pending.empty()) return OOA_END;
            r.storage.samples = r.decoder.finish();
            return deliver_pending(r, out);
        } catch (const ac4::PcmOverflow& error) {
            return overflow(r, error);
        }
    });
    if (status < OOA_OK && r.diagnostic.status == OOA_OK)
        return fail(r, status, OOA_STAGE_HOST_DELIVERY, "AC-4 worker failure");
    if (consumed && status >= OOA_OK) *consumed = used;
    return status;
#else
    (void)bytes;
    (void)consumed;
    return OOA_UNSUPPORTED;
#endif
}
} // namespace

ooa_status OOA_CALL ac4_anchor_gains(uint32_t layout, const ooa_ac4_object_update* p,
                                     const ooa_ac4_zone* zone, double divergence,
                                     const ooa_ac4_width* width, const ooa_ac4_anchor* anchor,
                                     const ooa_ac4_screen* screen, double* gains, uint32_t channels) noexcept {
    const auto unit = [](double x) { return x >= 0 && x <= 1; };
    if (!anchor || !unit(anchor->screen_factor) ||
        (anchor->screen_factor == 0 ? anchor->depth_exponent != 0
                                    : !(anchor->depth_exponent > 0 && anchor->depth_exponent <= 2)) ||
        !(anchor->distance_factor == 0 || anchor->distance_factor > 1))
        return OOA_INVALID_ARGUMENT;
    if (screen && !playback_screen(*screen).valid()) return OOA_INVALID_ARGUMENT;
    if (!width || !unit(width->x) || !unit(width->y) || !unit(width->z) ||
        !p || !zone || !gains || layout == OOA_LAYOUT_CUSTOM || p->active > 1 ||
        zone->zone_mask > OOA_AC4_ZONE_PROSCENIUM_ONLY || zone->elevation > 1 || zone->snap > 1 ||
        !unit(p->x) || !unit(p->y) || !(p->z >= -1 && p->z <= 1) ||
        !std::isfinite(p->gain) || p->gain < 0 || !unit(divergence))
        return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_AC4_ASF
    return guarded([&]() -> ooa_status {
        ooa_render_config config{};
        config.layout = layout;
        SpeakerLayout target;
        if (const auto s = render_target(config, target); s != OOA_OK) return s;
        if (target.size() != channels) return OOA_INVALID_ARGUMENT;
        // TS 103 448 §5.1.2 scales room coordinates before zone filtering.
        // The playback screen is independent of the mastering screen.
        double x = p->x, z = p->z;
        const bool anchored = anchor->screen_factor > 0;
        const bool has_height = std::ranges::any_of(target, [](const Speaker& speaker) {
            return speaker.position && speaker.position->elevation > 0;
        });
        if (anchored && screen)
            playback_screen(*screen).scale(x, p->y, z, anchor->screen_factor, anchor->depth_exponent, has_height);
        // TS 103 448 §5.1.3.2 and table 5. Extent weights still use Z on a reduced grid.
        if (has_height && !zone->elevation) z = 0;
        const bool snap = zone->snap && !anchored;
        // AC-4 transmits X, Y, Z. ADM names the axes width, depth, height.
        AdmCartesianState point{2 * x - 1, 1 - 2 * p->y, z, 1, {width->x, width->z, width->y}};
        const auto output = std::span(gains, channels);
        if (!p->active || snap) {
            std::ranges::fill(output, 0.0);
            if (p->active) {
                std::array<ac4::SnapSpeaker, 16> grid{}; // Up to 9.1.6.
                auto bus = std::span(grid).first(channels);
                snap_grid(layout, target, bus);
                output[ac4::snap_channel(bus, zone->zone_mask, zone->elevation, point.x, point.y, point.z)] = p->gain;
            }
            return OOA_OK;
        }
        // Build the interpolation grid from eligible speakers. Masking
        // after panning would lose a source sitting on a disabled speaker.
        detail::AllocentricPanner panner;
        const bool system_j = system_j_heights(layout);
        for (std::size_t i = 0; i < target.size(); ++i) {
            const auto role = target[i].role;
            if (eligible(layout, role, *zone)) panner.add(i, detail::speaker_label(role, system_j));
        }
        // TS 103 448 §5.2.4, pseudocode 15. In the [-1,1] cube the
        // half-separation equals the signalled divergence, capped by
        // the nearer wall. Both points share the same filtered grid.
        const double dx = std::min(divergence, 1 - std::abs(point.x));
        if (dx > 0) {
            std::array<double, 16> right; // Up to 9.1.6.
            if (channels > right.size()) return OOA_UNSUPPORTED;
            auto left = point;
            left.x -= dx;
            point.x += dx;
            panner.gains(left, output);
            panner.gains(point, std::span(right).first(channels));
            double power = 0;
            for (std::size_t i = 0; i < output.size(); ++i) {
                output[i] += right[i];
                power += output[i] * output[i];
            }
            const double norm = std::sqrt(power);
            for (auto& g : output) g = (g / norm) * p->gain;
        } else {
            panner.gains(point, output);
            for (auto& g : output) g *= p->gain;
        }
        return OOA_OK;
    });
#else
    (void)channels;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL ac4_width_gains(uint32_t layout, const ooa_ac4_object_update* p,
                                    const ooa_ac4_zone* zone, double divergence,
                                    const ooa_ac4_width* width, double* gains, uint32_t channels) noexcept {
    constexpr ooa_ac4_anchor room{};
    return ac4_anchor_gains(layout, p, zone, divergence, width, &room, nullptr, gains, channels);
}

ooa_status OOA_CALL ac4_divergence_gains(uint32_t layout, const ooa_ac4_object_update* p,
                                         const ooa_ac4_zone* zone, double divergence,
                                         double* gains, uint32_t channels) noexcept {
    constexpr ooa_ac4_width point{};
    return ac4_width_gains(layout, p, zone, divergence, &point, gains, channels);
}

ooa_status OOA_CALL ac4_point_gains(uint32_t layout, const ooa_ac4_object_update* p,
                                     const ooa_ac4_zone* zone, double* gains, uint32_t channels) noexcept {
    return ac4_divergence_gains(layout, p, zone, 0, gains, channels);
}

ooa_status OOA_CALL ac4_create(const ooa_ac4_config* config, ooa_ac4_reader** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
    ooa_ac4_config c{};
    if (const auto s = input(config, c, OOA_END_FIELD(ooa_ac4_config, input_mode)); s != OOA_OK) return s;
    const auto selection = c.required_flags & selector_flags;
    if (selection == selector_flags) return OOA_INVALID_ARGUMENT;
    if (selection && c.struct_size < OOA_END_FIELD(ooa_ac4_config, presentation)) return OOA_ABI_MISMATCH;
    const auto flags = c.required_flags & ~selector_flags;
    if ((flags & OOA_AC4_OAMD_LAYOUT_TRIM) && c.struct_size < OOA_END_FIELD(ooa_ac4_config, trim_layout))
        return OOA_ABI_MISMATCH;
    if (flags & OOA_AC4_OAMD_SCREEN_TRIM) {
        if (c.struct_size < OOA_END_FIELD(ooa_ac4_config, trim_screen)) return OOA_ABI_MISMATCH;
        constexpr uint32_t required = OOA_AC4_OAMD_LAYOUT_TRIM | OOA_AC4_BIND_ANCHORS;
        if ((flags & required) != required || !playback_screen(c.trim_screen).valid())
            return OOA_INVALID_ARGUMENT;
    }
    if (flags & ~(channel_flags | OOA_AC4_DIRECT_OBJECTS | direct_options | ajoc_flags | ajoc_options |
                  spatial_options | OOA_AC4_HFR))
        return OOA_UNSUPPORTED;
    if ((flags & OOA_AC4_HFR) && !(flags & (OOA_AC4_DIRECT_OBJECTS | OOA_AC4_GROUPED_CHANNELS | ajoc_flags)))
        return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_AJOC_RATES) && !(flags & ajoc_full)) return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_AJOC_QIN_ORDER) && !(flags & OOA_AC4_AJOC_ADAPTIVE_CORE)) return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_AJOC_MAIN) && !(flags & OOA_AC4_AJOC_BIND_SLOTS)) return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_AJOC_BIND_SLOTS) && !(flags & ajoc_objects)) return OOA_INVALID_ARGUMENT;
    if ((flags & (OOA_AC4_ALLOW_DISTRIBUTED_BEDS | OOA_AC4_WIDE_OBJECTS)) && !(flags & slot_options))
        return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_WIDE_OBJECTS) && (flags & OOA_AC4_AJOC_ADAPTIVE_CORE)) return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_BIND_ANCHORS) && !(flags & OOA_AC4_BIND_WIDTH)) return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_BIND_WIDTH) && !(flags & OOA_AC4_BIND_DIVERGENCE)) return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_BIND_DIVERGENCE) && !(flags & OOA_AC4_BIND_ZONES)) return OOA_INVALID_ARGUMENT;
    if ((flags & (OOA_AC4_BIND_ZONES | OOA_AC4_OAMD_LAYOUT_TRIM)) && !(flags & (OOA_AC4_BIND_OAMD | ajoc_objects)))
        return OOA_INVALID_ARGUMENT;
    // Main already binds slots and accepts one LFE. The dual flag opts
    // into a second low-frequency signal from the same direct bed.
    const auto main_options = (flags & OOA_AC4_AJOC_MAIN) ?
        flags & (OOA_AC4_GROUPED_CHANNELS | OOA_AC4_DIRECT_DUAL_LFE) : 0u;
    if ((flags & ajoc_flags) &&
        !std::has_single_bit(flags & ~(ajoc_options | spatial_options | OOA_AC4_HFR | main_options)))
        return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_DIRECT_OBJECTS) && (flags & channel_flags))
        return OOA_INVALID_ARGUMENT;
    const auto direct = flags & direct_options & ~main_options;
    if (direct && !(flags & OOA_AC4_DIRECT_OBJECTS)) return OOA_INVALID_ARGUMENT;
    if ((flags & OOA_AC4_DIRECT_BIND_SLOTS) && !(flags & OOA_AC4_BIND_OAMD)) return OOA_INVALID_ARGUMENT;
    if ((direct & OOA_AC4_DIRECT_DUAL_LFE) && (!(flags & OOA_AC4_DIRECT_LFE) || !(flags & OOA_AC4_DIRECT_BIND_SLOTS)))
        return OOA_INVALID_ARGUMENT;
    if (c.input_mode > OOA_BYTE_STREAM) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_AC4_ASF
#ifndef OOA_HAVE_AC4_AJOC
    if (flags & (ajoc_objects | OOA_AC4_DIRECT_QMF)) return OOA_UNSUPPORTED;
#endif
    return guarded([&]() -> ooa_status {
        auto reader = std::make_unique<ooa_ac4_reader>();
        if (flags & OOA_AC4_OAMD_LAYOUT_TRIM) {
            if (c.trim_layout == OOA_LAYOUT_CUSTOM) return OOA_INVALID_ARGUMENT;
            ooa_render_config target{};
            target.layout = c.trim_layout;
            SpeakerLayout speakers;
            if (const auto s = render_target(target, speakers); s != OOA_OK) return s;
            auto& layout = reader->trim_layout.emplace();
            layout.counts = detail::named_trim_layout(speakers);
            if (flags & OOA_AC4_BIND_ZONES) {
                layout.grid.resize(speakers.size());
                snap_grid(c.trim_layout, speakers, layout.grid);
            }
        }
        reader->configure(c);
        *out = reader.release();
        return OOA_OK;
    });
#else
    return OOA_UNSUPPORTED;
#endif
}

void OOA_CALL ac4_destroy(ooa_ac4_reader* reader) noexcept { delete reader; }

ooa_status OOA_CALL ac4_push(ooa_ac4_reader* reader, const uint8_t* bytes, uint32_t count,
                             uint32_t* consumed, ooa_ac4_block* out) noexcept {
    if (!consumed) return OOA_INVALID_ARGUMENT;
    *consumed = 0;
    if (count && !bytes) return OOA_INVALID_ARGUMENT;
    if (reader && reader->config.input_mode == OOA_ACCESS_UNIT && !count) return OOA_INVALID_ARGUMENT;
    return advance(reader, {bytes, count}, consumed, out);
}

ooa_status OOA_CALL ac4_finish(ooa_ac4_reader* reader, ooa_ac4_block* out) noexcept {
    return advance(reader, {}, nullptr, out);
}

ooa_status OOA_CALL ac4_reset(ooa_ac4_reader* reader, uint64_t epoch) noexcept {
    if (!reader) return OOA_INVALID_ARGUMENT;
    const auto status = guarded([&] {
        // An empty decoder queue can allocate. Keep the old grid until construction succeeds.
        ooa_ac4_reader fresh{};
        const auto config = reader->config;
        fresh.trim_layout = std::move(reader->trim_layout);
        *reader = std::move(fresh);
        reader->configure(config);
        reader->config.epoch = epoch;
        return OOA_OK;
    });
    if (status != OOA_OK) {
        auto& d = reader->diagnostic;
        d = {};
        d.status = status;
        d.stage = OOA_STAGE_INPUT;
        d.epoch = reader->config.epoch;
        d.message = "AC-4 reset failed";
    }
    return status;
}

ooa_status OOA_CALL ac4_diagnostic(const ooa_ac4_reader* reader, ooa_diagnostic* out) noexcept {
    if (!reader) return OOA_INVALID_ARGUMENT;
    return output(out, reader->diagnostic);
}
#ifdef OOA_HAVE_AC4_ASF
namespace {
using Playback = ooa_ac4_playback;

ooa_status program_error(Playback& p, const Playback::Program& program) {
    p.diagnostic = program.reader->diagnostic;
    p.diagnostic.element_known = 1;
    p.diagnostic.element_index = &program - p.programs.data();
    return p.diagnostic.status;
}

// Rate fractions are powers of two and fixed for the lifetime of each
// decoder. The slowest frame defines the next common cut, regardless of
// how many input frames each QMF or resampler needs to produce it.
ooa_status interval(Playback& p, ooa_ac4_interval* out) {
    unsigned span = 1;
    for (const auto& program : p.programs) {
        if (program.ready.empty()) return OOA_NEED_INPUT;
        span = std::max(span, program.ready.front().block.rate_fraction);
    }
    const auto& first = p.programs.front().ready.front().block;
    ooa_ac4_interval result{};
    result.selected_id = p.selected;
    result.start_sample = first.start_sample;
    result.sample_rate = first.sample_rate;
    for (const auto& program : p.programs) {
        const auto& frames = program.ready;
        const auto count = span / frames.front().block.rate_fraction;
        if (frames.size() < count) return OOA_NEED_INPUT;
        const auto& last = frames[count - 1].block;
        const auto samples = last.start_sample + last.frames - frames.front().block.start_sample;
        if (frames.front().block.start_sample != result.start_sample ||
            (result.frames && result.frames != samples)) {
            fail(*program.reader, OOA_CORRUPT, OOA_STAGE_TIMELINE,
                 "AC-4 presentations disagree on sample interval", &last);
            return program_error(p, program);
        }
        result.frames = static_cast<uint32_t>(samples);
    }
    p.views.clear();
    for (auto& program : p.programs) {
        program.borrowed = span / program.ready.front().block.rate_fraction;
        for (unsigned i = 0; i < program.borrowed; ++i)
            p.views.push_back(program.ready[i].block);
    }
    result.blocks = array(p.views);
    return output(out, result);
}

ooa_status advance_playback(Playback* p, std::span<const uint8_t> bytes, uint32_t* consumed,
                            ooa_ac4_interval* out) noexcept {
    if (!p || !out) return OOA_INVALID_ARGUMENT;
    if (out->struct_size < OOA_END_FIELD(ooa_ac4_interval, blocks)) return OOA_ABI_MISMATCH;
    if (p->diagnostic.status != OOA_OK) return p->diagnostic.status;
    if (consumed && p->draining) return OOA_INVALID_STATE;
    if (p->ended) return OOA_END;
    auto& first = *p->programs.front().reader;
    uint32_t used{};
    const auto status = guarded([&]() -> ooa_status {
        for (auto& program : p->programs) {
            for (unsigned i = 0; i < program.borrowed; ++i) program.ready.pop_front();
            program.borrowed = 0;
        }
        if (consumed) {
            // One framing buffer and one TOC parse for every transmission.
            return transmission(first, bytes, used, [&](const Ac4Inspection& info, auto au) -> ooa_status {
                for (auto& program : p->programs) {
                    auto& r = *program.reader;
                    ooa_ac4_block block{};
                    block.struct_size = sizeof(block);
                    try {
                        const auto s = decode_frame(r, info, au, &block);
                        if (s < OOA_OK) return program_error(*p, program);
                        if (s == OOA_OK) program.save(block);
                    } catch (const ac4::PcmOverflow& e) {
                        overflow(r, e);
                        return program_error(*p, program);
                    }
                }
                return interval(*p, out);
            });
        }
        if (!p->draining) {
            p->draining = true;
            for (auto& program : p->programs) {
                for (;;) {
                    ooa_ac4_block block{};
                    block.struct_size = sizeof(block);
                    const auto s = ac4_finish(program.reader.get(), &block);
                    if (s == OOA_END) break;
                    if (s != OOA_OK) {
                        // The partial transmission belongs to every presentation.
                        if (!first.partial.empty()) return s;
                        return program_error(*p, program);
                    }
                    program.save(block);
                }
            }
        }
        const auto s = interval(*p, out);
        if (s != OOA_NEED_INPUT) return s;
        // Each decoder has accepted the same AU count and checked its
        // own final fragment. All complete intervals have been returned.
        p->ended = true;
        return OOA_END;
    });
    if (status < OOA_OK && p->diagnostic.status == OOA_OK) {
        if (first.diagnostic.status == OOA_OK)
            fail(first, status, OOA_STAGE_HOST_DELIVERY, "AC-4 playback worker failure");
        p->diagnostic = first.diagnostic;
    }
    if (consumed && status >= OOA_OK) *consumed = used;
    return status;
}
} // namespace
#endif

ooa_status OOA_CALL ac4_playback_create(ooa_array configs, ooa_ac4_playback** out) noexcept {
    if (!out) return OOA_INVALID_ARGUMENT;
    *out = nullptr;
#ifdef OOA_HAVE_AC4_ASF
    if (!configs.count) return OOA_INVALID_ARGUMENT;
    return guarded([&]() -> ooa_status {
        auto p = std::make_unique<Playback>();
        const auto status = each<ooa_ac4_config>(configs, OOA_END_FIELD(ooa_ac4_config, presentation),
                                                [&](const ooa_ac4_config& c) -> ooa_status {
            if (!(c.required_flags & OOA_AC4_PRESENTATION_ID)) return OOA_INVALID_ARGUMENT;
            if (!p->programs.empty()) {
                const auto& first = p->programs.front().reader->config;
                if (c.epoch != first.epoch || c.input_mode != first.input_mode) return OOA_INVALID_ARGUMENT;
                for (const auto& program : p->programs)
                    if (program.reader->config.presentation == c.presentation) return OOA_INVALID_ARGUMENT;
            }
            ooa_ac4_reader* reader{};
            const auto s = ac4_create(&c, &reader);
            if (s != OOA_OK) return s;
            p->programs.push_back({std::unique_ptr<ooa_ac4_reader>(reader), {}});
            return OOA_OK;
        });
        if (status != OOA_OK) return status;
        p->selected = p->programs.front().reader->config.presentation;
        *out = p.release();
        return OOA_OK;
    });
#else
    (void)configs;
    return OOA_UNSUPPORTED;
#endif
}

void OOA_CALL ac4_playback_destroy(ooa_ac4_playback* p) noexcept { delete p; }

ooa_status OOA_CALL ac4_playback_push(ooa_ac4_playback* p, const uint8_t* bytes, uint32_t count,
                                     uint32_t* consumed, ooa_ac4_interval* out) noexcept {
    if (!consumed) return OOA_INVALID_ARGUMENT;
    *consumed = 0;
    if (!p || (count && !bytes)) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_AC4_ASF
    if (!count && p->programs.front().reader->config.input_mode == OOA_ACCESS_UNIT) return OOA_INVALID_ARGUMENT;
    return advance_playback(p, {bytes, count}, consumed, out);
#else
    (void)out;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL ac4_playback_finish(ooa_ac4_playback* p, ooa_ac4_interval* out) noexcept {
#ifdef OOA_HAVE_AC4_ASF
    return advance_playback(p, {}, nullptr, out);
#else
    (void)out;
    return p ? OOA_UNSUPPORTED : OOA_INVALID_ARGUMENT;
#endif
}

ooa_status OOA_CALL ac4_playback_reset(ooa_ac4_playback* p, uint64_t epoch) noexcept {
    if (!p) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_AC4_ASF
    for (auto& program : p->programs) {
        if (ac4_reset(program.reader.get(), epoch) != OOA_OK) return program_error(*p, program);
        program.ready.clear();
        program.borrowed = 0;
    }
    p->views.clear();
    p->diagnostic = {};
    p->draining = p->ended = false;
    return OOA_OK;
#else
    (void)epoch;
    return OOA_UNSUPPORTED;
#endif
}

ooa_status OOA_CALL ac4_playback_diagnostic(const ooa_ac4_playback* p, ooa_diagnostic* out) noexcept {
    if (!p) return OOA_INVALID_ARGUMENT;
    return output(out, p->diagnostic);
}

ooa_status OOA_CALL ac4_playback_select(ooa_ac4_playback* p, uint32_t id) noexcept {
    if (!p) return OOA_INVALID_ARGUMENT;
#ifdef OOA_HAVE_AC4_ASF
    if (p->ended || p->diagnostic.status != OOA_OK) return OOA_INVALID_STATE;
    for (const auto& program : p->programs)
        if (program.reader->config.presentation == id) {
            p->selected = id;
            return OOA_OK;
        }
    return OOA_NOT_FOUND;
#else
    (void)id;
    return OOA_UNSUPPORTED;
#endif
}
} // namespace host
