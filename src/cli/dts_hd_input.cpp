// SPDX-License-Identifier: Apache-2.0
#include "dts_hd_input.hpp"
#include "../byte_order.hpp"
#include "../container/iso_audio.hpp"
#include "../container/reader.hpp"
#include "../dts/hd_layout.hpp"
#include <bit>
#include <fstream>
#include <stdexcept>
#ifdef OOA_CLI_DTS
#include "dts_raw.hpp"
#include <ooa/dts_seek.hpp>
#include "../dts/core_span.hpp"
#include "../dts/hd_objects.hpp"
#include "../dts/height.hpp"
#include "../dts/speaker_masks.hpp"
#include "../dts/xll_buffer.hpp"
#include <algorithm>
#include <array>
#endif

namespace cli {
namespace {
#ifdef OOA_CLI_DTS
DtsHdKind xll_kind(const ooa::DtsHdAsset &asset) {
    const auto &frame = asset.xll;
    if (ooa::dts::hd_object_prefix(frame)) return DtsHdKind::objects;
    if (ooa::dts::height_prefix(frame)) return DtsHdKind::fixed_heights;
    return asset.component_mask == static_cast<unsigned>(ooa::DtsHdComponentKind::xll)
               ? DtsHdKind::xll : DtsHdKind::ma;
}

unsigned construction_for(const ooa::DtsHdAsset &asset);

DtsHdUnit classify(const ooa::DtsAccessUnitResult &unit) {
    using enum ooa::DtsHdComponentKind;
    const auto &asset = unit.asset();
    const auto frames = [&](unsigned rate) {
        if (!unit.hd.static_fields) return 0u;
        const auto count = ooa::dts::exss_samples(unit.hd.duration_samples, unit.hd.reference_clock, rate);
        if (!count) throw std::runtime_error("DTS-HD duration is not an integral number of samples");
        return *count;
    };
    const auto dts_groups = [&] {
        return asset.channel_mask ? asset.channel_mask
            : ooa::dts::xll_speaker_groups(ooa::dts::immediate_xll_mask(asset));
    };
    if (!unit.has_core() && asset.component_mask == static_cast<unsigned>(xll)) {
        const bool pending = asset.xll_delay_frames || !asset.xll.navi_bytes;
        return {.bytes = unit.consumed_bytes, .rate = asset.sample_rate, .frames = frames(asset.sample_rate),
                .channels = asset.channels, .kind = pending ? DtsHdKind::pending_xll : xll_kind(asset),
                .buffered_xll = pending || asset.xll_buffer_bytes != 0, .channel_mask = dts_groups(),
                .construction = 17};
    }
    if (!unit.has_core() && asset.component_mask == static_cast<unsigned>(lbr))
        return {.bytes = unit.consumed_bytes, .rate = asset.sample_rate, .frames = frames(asset.sample_rate),
                .channels = asset.channels, .kind = DtsHdKind::express};
    const auto has = [&](auto component) { return asset.component_mask & static_cast<unsigned>(component); };
    if (!unit.has_core() && has(core)) {
        // The asset clock and extension remain identifiable even when
        // only the Core sync word is present. AMODE needs the full Core.
        const auto construction = construction_for(asset);
        const bool pending = has(xll) && (asset.xll_delay_frames || !asset.xll.navi_bytes);
        const auto kind = construction == 20 ? DtsHdKind::hra :
                          construction != 21 ? DtsHdKind::pending_core :
                          pending ? DtsHdKind::pending_xll : xll_kind(asset);
        return {.bytes = unit.consumed_bytes, .rate = asset.sample_rate, .frames = frames(asset.sample_rate),
                .channels = asset.channels, .kind = kind,
                .buffered_xll = pending || asset.xll_buffer_bytes != 0,
                .channel_mask = has(xll) ? dts_groups() : asset.channel_mask,
                .construction = construction, .split_core = true};
    }
    const auto &base = unit.core;
    const bool embedded = base.extension_present && base.extension_id == 6;
    if (base.in_exss && asset.component_mask == static_cast<unsigned>(core)) {
        return {.bytes = unit.consumed_bytes, .rate = base.sample_rate, .frames = base.samples,
                .channels = asset.channels, .kind = base.audio_mode == 1 ? DtsHdKind::dual_mono : DtsHdKind::core,
                .channel_mask = asset.channel_mask, .core_rate = base.sample_rate, .core_frames = base.samples,
                .construction = 19};
    }
    // A primary asset may describe its separate Core in ExSS without
    // carrying any of its coded components in the extension payload.
    const bool separate_only = (asset.component_mask & 1u) && !(asset.component_mask & ~0x0fu);
    if (unit.has_core() && (!unit.has_hd() || separate_only)) {
        auto kind = DtsHdKind::core;
        if (base.audio_mode == 1) kind = DtsHdKind::dual_mono;
        else if (embedded) kind = DtsHdKind::hra;
        else if (base.extension_present && base.extension_id == 0) kind = DtsHdKind::es;
        else if (base.extension_present && base.extension_id == 2) kind = DtsHdKind::x96;
        const unsigned factor = kind == DtsHdKind::x96 ? 2 : 1;
        const auto count = base.samples + base.padding_samples();
        return {.bytes = unit.consumed_bytes, .rate = factor * base.sample_rate,
                .frames = factor * count, .channels = 0, .kind = kind, .core_clock = true,
                .core_rate = base.sample_rate, .core_frames = count, .construction = embedded ? 3u : 0u};
    }
    if (unit.has_core() && has(xll)) {
        // Table E-2. The timing of the compatible Core and the lossless
        // asset is identical, but their PCM rates can differ by 2x or 4x.
        const auto construction = base.in_exss ? 21u : !base.extension_present ? 14u :
                                  base.extension_id == 0 ? 15u : 16u;
        const bool pending = asset.xll_delay_frames || !asset.xll.navi_bytes;
        return {.bytes = unit.consumed_bytes, .rate = asset.sample_rate, .frames = frames(asset.sample_rate),
                .channels = asset.channels, .kind = pending ? DtsHdKind::pending_xll : xll_kind(asset),
                .buffered_xll = pending || asset.xll_buffer_bytes != 0, .channel_mask = dts_groups(),
                .core_rate = base.sample_rate, .core_frames = base.samples, .construction = construction,
                .incompatible_core = pending && ooa::dts::xll_requires_preroll(unit)};
    }
    const bool hra = unit.has_core() && !has(xll) && (embedded || has(xxch) || has(x96) || has(xbr));
    if (!hra) throw ooa::dts::FileError({}, "unsupported DTS-HD presentation", ooa::dts::FileError::Kind::unsupported);
    const unsigned factor = ooa::dts::hra_uses_x96(asset) ? 2 : 1;
    return {.bytes = unit.consumed_bytes, .rate = factor * base.sample_rate,
            .frames = factor * base.samples, .channels = asset.channels, .kind = DtsHdKind::hra,
            .channel_mask = asset.channel_mask, .core_rate = base.sample_rate, .core_frames = base.samples,
            .construction = construction_for(asset)};
}

// Table E-2. A multi-asset dtsh sample entry describes the first
// physical asset, independently of the selected presentation.
unsigned construction_for(const ooa::DtsHdAsset &asset) {
    // Table 7-15 component masks in E-2 order. Zero denotes an unlisted combination.
    constexpr std::array masks{
        0x001u, 0x009u, 0x003u, 0x005u, // 1..4, Core substream only
        0x041u, 0x021u, 0x029u, 0x023u, 0x061u, // 5..9, XXCH / XBR
        0x081u, 0x089u, 0x083u, 0x0c1u, // 10..13, X96 in ExSS
        0x201u, 0x209u, 0x205u, 0x200u, 0x100u, // 14..18, XLL / LBR
        0x010u, 0x050u, 0x210u // 19..21, Core in ExSS
    };
    const auto match = std::ranges::find(masks, asset.component_mask);
    return match == masks.end() ? 0 : static_cast<unsigned>(match - masks.begin()) + 1;
}

// A directory can reorder descriptors at every AU. Bind each selected
// XLL asset against the original Core and keep its logical ID.
void mixed_xll(const ooa::DtsAccessUnitResult &unit, std::span<const uint8_t> bytes, unsigned mask,
               auto visit) {
    for (const auto &asset : std::span(unit.hd.assets).first(unit.hd.asset_count)) {
        if (!(mask & (1u << asset.index)) ||
            !(asset.component_mask & static_cast<unsigned>(ooa::DtsHdComponentKind::xll))) continue;
        auto part = unit;
        if (const auto error = ooa::dts::ExssSelection::select_asset(part, bytes, asset.index); !error.empty())
            throw std::runtime_error(std::string(error));
        visit(part);
    }
}
#endif

bool matches_track_rate(const ooa::container::AudioTrack &track, unsigned rate) {
    const auto hz = track.sample_rate;
    if (hz == rate) return true;
    // TS 102 114 E.2.2.2. Without ddts, dtse exposes the AudioSampleEntry
    // base rate. ExSS supplies the PCM clock even for a shared asset.
    return track.sample_entry == "dtse" && track.decoder_config.empty() && hz == 2 * rate &&
           (hz == 32000 || hz == 44100 || hz == 48000);
}

DtsHdUnit inspect(std::span<const uint8_t> bytes, int64_t position, size_t offset,
                  std::optional<unsigned> presentation = {}, const ooa::container::AudioTrack *track = nullptr,
                  ooa::dts::ExssStatics *history = nullptr) {
#ifdef OOA_CLI_DTS
    auto unit = history ? ooa::dts::inspect_exss_chain(bytes, true, *history)
                        : ooa::dts::inspect_exss_chain(bytes, true);
    if (unit.status != ooa::DtsProbeStatus::frame_ready)
        throw std::runtime_error("invalid DTS-HD AU at packet position " + std::to_string(position) +
                                 ", offset " + std::to_string(offset + unit.byte_offset) +
                                 ": " + std::string(unit.error));
    const auto &hd = unit.hd;
    const auto assets = std::span(hd.assets).first(hd.asset_count);
    const auto presentations = hd.presentation_count;
    const bool directory = hd.requires_presentation();
    if (track && track->quicktime_frames_per_packet) {
        // QuickTime muxers use dtsc for a complete DTS packet, including
        // extensions. Check the coded bed, before rendering any height objects.
        const auto embedded = static_cast<unsigned>(ooa::DtsHdComponentKind::core);
        if (directory || (unit.asset().component_mask & embedded))
            throw std::runtime_error("unsupported QuickTime DTS asset directory or embedded Core");
        auto channels = unit.asset().channels;
        if (!unit.has_hd()) {
            const auto &core = unit.core;
            const auto roles = ooa::dts::core_primary_order(core.audio_mode);
            if (roles.empty() || (core.extension_present && core.extension_id == 6))
                throw std::runtime_error("unsupported QuickTime DTS Core channel layout");
            channels = static_cast<unsigned>(roles.size()) + (core.lfe != 0) +
                       (core.extension_present && core.extension_id == 0);
        }
        if (channels != track->channels)
            throw std::runtime_error("QuickTime DTS channel count disagrees with the coded access unit");
    }
    // Selecting a Core-only primary removes the supplemental descriptors
    // from the decoding view. Resolve the container description first.
    std::optional<DtsSampleEntry> entry;
    if (directory) {
        if (unit.exss_offset && hd.has_external_primary()) {
            const auto &core = unit.core;
            const auto code = !core.extension_present ? 1u : core.extension_id == 0 ? 2u :
                              core.extension_id == 6 ? 3u : core.extension_id == 2 ? 4u : 0u;
            entry = DtsSampleEntry{core.sample_rate * (code == 4 ? 2u : 1u), code, 0, true};
        } else {
            const auto &first = assets.front();
            entry = DtsSampleEntry{first.sample_rate, construction_for(first), first.channel_mask, hd.multiple_assets()};
        }
        if (track && track->sample_rate && !matches_track_rate(*track, entry->rate) &&
            std::ranges::find(assets, track->sample_rate, &ooa::DtsHdAsset::sample_rate) == assets.end())
            throw std::runtime_error("DTS-HD track rate does not match any asset");
    }

    // Unselected packets use the shared reference clock. Decoding a
    // different programme must not depend on another asset's PCM clock.
    DtsHdUnit result{};
    if (directory && !presentation) {
        result = {unit.consumed_bytes, hd.reference_clock, hd.duration_samples, 0, DtsHdKind::directory};
    } else {
        // A mix follows the lowest active ID, independently of the first
        // physical asset used for ddts. The reader validates all contributions.
        const auto mask = presentation && *presentation < hd.presentation_count
                              ? hd.presentations[*presentation].asset_masks[0] : 0u;
        const bool mix = std::popcount(mask) > 1;
        bool pending{}, preroll{};
        unsigned pending_cores{};
        if (mix) mixed_xll(unit, bytes, mask, [&](const auto &part) {
            const auto &asset = part.asset();
            if (asset.xll_delay_frames || !asset.xll.navi_bytes) {
                pending = true;
                preroll |= ooa::dts::xll_requires_preroll(part);
                if (!part.has_core() && asset.components[0].kind == ooa::DtsHdComponentKind::core)
                    pending_cores |= 1u << asset.index;
            }
        });
        // Selecting a separate primary can discard the directory.
        const bool split_mix = mix && std::ranges::any_of(assets, [&](const auto &asset) {
            const auto &first = asset.components[0];
            return (mask & (1u << asset.index)) && first.kind == ooa::DtsHdComponentKind::core &&
                   first.sync_distance != 1;
        });
        const auto error = mix ? ooa::dts::ExssSelection::select_asset(unit, bytes, std::countr_zero(mask))
                               : ooa::dts::ExssSelection{presentation}.apply(unit, bytes);
        if (!error.empty()) throw std::runtime_error(std::string(error));
        result = classify(unit);
        if (mix) {
            result.kind = DtsHdKind::mix;
            result.buffered_xll = pending;
            result.mix_preroll = preroll;
            result.pending_mix_cores = pending_cores;
            result.split_core = split_mix;
        }
        result.asset_index = unit.asset().index;
        result.asset_mask = mask;
    }
    result.presentations = presentations;
    result.directory_entry = entry;
    return result;
#else
    throw std::runtime_error("DTS-HD containers require OOA_BUILD_STREAMS=ON");
#endif
}

// TS 102 114 E.2.2.3. The native index checks the ddts field lengths and
// clock. Bind that description to the first physical asset and compare the
// selected presentation's duration, which can use a different sample rate.
void check_iso_description(const ooa::container::AudioTrack &track, const DtsHdUnit &unit,
                           TimedAudioInput::AuClock clock) {
    if (track.sample_entry == "mp4a") {
        if (!unit.core_clock || (unit.kind != DtsHdKind::core && unit.kind != DtsHdKind::dual_mono))
            throw std::runtime_error("expected DTS Core in MPEG-4 audio sample entry");
        return;
    }
    DtsSampleEntry entry{unit.rate, unit.construction, unit.channel_mask, false};
    if (unit.directory_entry) entry = *unit.directory_entry;
    else if (unit.core_clock && unit.kind != DtsHdKind::hra)
        entry.construction = unit.kind == DtsHdKind::x96 ? 4u : unit.kind == DtsHdKind::es ? 2u : 1u;
    else if (unit.kind == DtsHdKind::express) entry.construction = 18;

    const auto [rate, construction, groups, multiple] = entry;
    const bool core = construction == 1 || construction == 2 || construction == 4;
    const auto expected = multiple ? "dtsh" : core ? "dtsc" : construction == 17 ? "dtsl" :
                          construction == 18 ? "dtse" : "dtsh";
    if (track.sample_entry != expected)
        throw std::runtime_error("DTS-HD sample entry disagrees with the coded access unit");
    const auto &data = track.decoder_config;
    if (data.empty()) return; // Legacy single-asset dtse has no ddts.
    if (track.sample_rate != rate)
        throw std::runtime_error("DTS-HD ddts rate disagrees with the first asset");
    // Tables E-5 and 7-10 share speaker group bits.
    const auto layout = ooa::read_be<uint16_t>(data.data() + 17);
    if (groups && layout && layout != groups)
        throw std::runtime_error("DTS-HD ddts speaker groups disagree with the coded DTS bed");
    const auto flags = data[13], modifiers = data[19];
    const auto frames = ooa::container::dts_frame_samples(data);
    // Table E-3. In-asset Core has no separate Core substream size or layout.
    if (construction >= 19 && ((ooa::read_be<uint32_t>(data.data() + 13) >> 4) & 0xfffff) != (31u << 14))
        throw std::runtime_error("expected DTS-HD in-asset CoreLayout 31 and CoreSize 0");
    if (((flags >> 1) & 31u) != construction || bool(modifiers & 0x80) != multiple ||
        (construction != 18 && (modifiers & 0x40)) ||
        uint64_t{frames} * clock.rate != uint64_t{rate} * clock.frames)
        throw std::runtime_error("DTS-HD ddts description disagrees with the coded access unit");
}
} // namespace

// Counting can run ahead by one Matroska Block. Keep the AU boundaries
// from that pass so each ExSS layer inherits its own preceding directory.
struct DtsHdInput::PacketCounter {
    std::deque<Interval> &intervals;
    ooa::dts::ExssStatics history{};

    int64_t operator()(std::span<const uint8_t> bytes, int64_t position,
                       TimedAudioInput::AuClock clock, const ooa::container::AudioTrack &track, bool queue) {
        const auto size = bytes.size();
        int64_t count = 0;
        const auto packet = track.quicktime_frames_per_packet;
        while (!bytes.empty()) {
            const auto unit = inspect(bytes, position, size - bytes.size(), {}, packet ? &track : nullptr, &history);
            // Two short Core AUs can sum to the nominal duration.
            if ((track.fragmented || packet) && unit.bytes != size)
                throw std::runtime_error("expected one DTS-HD AU per compressed audio packet");
            const auto frames = unit.samples_at(clock.rate, clock.frames);
            if (packet) {
                // Compare the declared packet on the full presentation clock,
                // even when this reader produces only the lower-rate Core.
                if (unit.rate && unit.rate != track.sample_rate)
                    throw std::runtime_error("QuickTime DTS sample rate disagrees with the coded access unit");
                if (*packet && uint64_t{*packet} * clock.rate != uint64_t{track.sample_rate} * frames)
                    throw std::runtime_error("QuickTime DTS packet duration disagrees with the coded access unit");
            }
            if (queue) intervals.push_back({static_cast<unsigned>(unit.bytes), frames});
            count += frames;
            bytes = bytes.subspan(unit.bytes);
        }
        return count;
    }
};

unsigned DtsHdUnit::samples_at(unsigned hz, unsigned nominal) const {
    if (core_clock && core_rate == hz) return core_frames;
    const bool compatible = hz == core_rate || (construction == 16 && hz == 2 * core_rate) ||
                            needs_core_clock(DtsHdKind::core);
    if (rate && kind != DtsHdKind::directory && rate != hz && !compatible)
        throw std::runtime_error("DTS-HD access unit disagrees with the track sample rate");
    if (core_clock) return frames;
    // Inherited ExSS fields use the initial clock. A multi-asset packet
    // can store an unselected programme first, at another sample rate.
    if (uint64_t{frames} * hz != uint64_t{nominal} * rate ||
        (core_rate && uint64_t{core_frames} * hz != uint64_t{nominal} * core_rate))
        throw std::runtime_error("DTS-HD access unit duration changed within the track");
    return nominal;
}

DtsHdUnit dts_hd_unit(std::span<const uint8_t> bytes, std::optional<unsigned> presentation) {
    return inspect(bytes, 0, 0, presentation);
}

DtsCoreFormat first_core_format(const std::filesystem::path &path, std::optional<unsigned> stream,
                                std::optional<unsigned> presentation, std::optional<unsigned> mix_asset) {
#ifdef OOA_CLI_DTS
    // A split Core needs its first complete coding window to establish
    // the PCM clock. Read the indexed packets before applying any edits.
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < 0) throw ooa::dts::FileError({}, "cannot open DTS input", ooa::dts::FileError::Kind::io);
    ooa::container::Reader probe(file, static_cast<uint64_t>(size));
    const auto *track = stream || probe.file ? &probe.select(stream, {ooa::container::Codec::dts}) : nullptr;
    std::vector<uint8_t> packet;
    size_t next{};
    DtsRawInput raw(file, track ? std::nullopt : ooa::dts::read_hd_file(file));
    std::span<const uint8_t> bytes;
    ooa::dts::CoreSpan span;
    ooa::dts::ExssSelection selection{presentation};
    for (;;) {
        if (!track) bytes = raw.next().unit;
        else if (bytes.empty() && next < track->packets.size()) {
            probe.packet(*track, track->packets[next++], packet);
            bytes = packet;
        }
        if (bytes.empty()) throw std::runtime_error("DTS track ended before the first complete Core frame");
        auto unit = ooa::dts::inspect_exss_chain(bytes, true, selection.statics);
        if (unit.status != ooa::DtsProbeStatus::frame_ready) throw std::runtime_error(std::string(unit.error));
        const auto au = bytes.first(unit.consumed_bytes);
        const auto error = mix_asset ? ooa::dts::ExssSelection::select_asset(unit, au, *mix_asset)
                                     : selection.apply(unit, au);
        if (!error.empty()) throw std::runtime_error(std::string(error));
        if (const auto error = span.push(unit, au); !error.empty())
            throw std::runtime_error(std::string(error));
        if (unit.has_core()) {
            // The last fragment can omit the layout from the sync AU.
            // A compatible bed and a wider XLL bed may share a clock.
            if (!unit.hd.static_fields) {
                auto &asset = unit.asset();
                asset.sample_rate = span.layout().rate;
                asset.channels = span.layout().channels;
                asset.channel_mask = span.layout().groups;
            }
            return {unit.core.sample_rate, unit.core.audio_mode == 1 ? DtsHdKind::dual_mono : DtsHdKind::core,
                    ooa::dts::xll_requires_preroll(unit)};
        }
        bytes = bytes.subspan(unit.consumed_bytes);
    }
#else
    throw std::runtime_error("DTS-HD containers require OOA_BUILD_STREAMS=ON");
#endif
}

bool DtsHdUnit::needs_mix_preroll(const std::filesystem::path &path, std::optional<unsigned> stream) const {
    if (mix_preroll) return true;
    for (auto mask = pending_mix_cores; mask; mask &= mask - 1)
        if (first_core_format(path, stream, {}, std::countr_zero(mask)).xll_preroll) return true;
    return false;
}

void DtsHdUnit::resolve_core(const std::filesystem::path &path, std::optional<unsigned> stream,
                             std::optional<unsigned> presentation, DtsHdKind selected) {
    mix_preroll = needs_mix_preroll(path, stream);
    if (needs_core_clock(selected) || (kind == DtsHdKind::pending_xll && split_core)) {
        const auto core = first_core_format(path, stream, presentation);
        core_rate = core.rate;
        incompatible_core = core.xll_preroll;
    }
}

bool DtsHdUnit::needs_xll_preroll(DtsHdKind selected, const DtsXllStart *start) const {
    if (selected == DtsHdKind::mix) return mix_preroll;
    if (kind != DtsHdKind::pending_xll) return false;
    // An independent asset can deliver muted speaker intervals, but
    // only a complete reference can establish its spatial output.
    if (construction == 17)
        return selected == DtsHdKind::objects || selected == DtsHdKind::fixed_heights ||
               (selected == DtsHdKind::native_auto && (!start || start->kind == DtsHdKind::fixed_heights));
    // A change of element set or layout must occur at a delivery boundary.
    const bool grouped = start ? start->inside_core : construction == 21;
    if (selected == DtsHdKind::objects) return grouped;
    if (selected == DtsHdKind::ma || selected == DtsHdKind::native_auto)
        return rate != core_rate || (grouped && incompatible_core);
    return selected == DtsHdKind::fixed_heights;
}

DtsXllStart first_xll_presentation(const std::filesystem::path &path, std::optional<unsigned> stream,
                                   std::optional<unsigned> presentation, DtsHdKind kind,
                                   DtsXllGoal goal, std::optional<int64_t> max_preroll) {
#ifdef OOA_CLI_DTS
    std::optional<DtsHdInput> probe;
    std::ifstream file;
    if (stream) probe.emplace(path, stream, presentation);
    else file.open(path, std::ios::binary);
    DtsRawInput raw(file, probe ? std::nullopt : ooa::dts::read_hd_file(file));
    DtsXllStart start;
    // The XLL queue runs on physical AU boundaries. Core references are
    // reconstructed later by the reader, after the last fragment arrives.
    struct Timing {
        ooa::dts::XllBuffer buffer;
        ooa::dts::HdLayout layout;
        bool acquired{}, inactive{};
    };
    std::array<Timing, 32> timings; // Four ExSS layers, eight logical asset IDs each.
    ooa::dts::ExssSelection selection{presentation};
    unsigned mix_rate{}, buffered_assets{};
    try {
        for (;;) {
            const auto bytes = probe ? probe->next() : raw.next().unit;
            if (bytes.empty()) {
                if (kind == DtsHdKind::mix && goal == DtsXllGoal::common_start)
                    throw std::runtime_error("DTS track ended before all active XLL assets were ready on the same AU");
                throw std::runtime_error("DTS track ended before each active XLL asset delivered a frame");
            }
            auto unit = ooa::dts::inspect_exss_chain(bytes, true, selection.statics);
            if (unit.status != ooa::DtsProbeStatus::frame_ready) throw std::runtime_error(std::string(unit.error));
            bool waiting{};
            std::optional<unsigned> frames;
            const auto acquire = [&](ooa::DtsAccessUnitResult &part) {
                auto &asset = part.asset();
                auto &timing = timings[asset.index];
                if (timing.inactive && ooa::dts::independent_xll_start(asset)) timing = {};
                auto &[buffer, layout, acquired, inactive] = timing;
                inactive = false;
                if (const auto error = layout.configure(part.hd, asset, kind == DtsHdKind::mix); !error.empty())
                    throw std::runtime_error(std::string(error));
                const auto due = buffer.select(asset, bytes.subspan(part.exss_offset));
                // Every XLL contributes the same duration, measured on
                // the primary asset's output clock even during preroll.
                const auto rate = mix_rate ? mix_rate : layout.rate;
                const auto count = ooa::dts::exss_samples(layout.duration, layout.clock, rate);
                if (!count || !layout.matches(part, *count, rate) || (frames && *frames != *count))
                    throw std::runtime_error("DTS-HD preroll duration mismatch");
                frames = count;
                acquired |= !due.frame.empty();
                waiting |= goal == DtsXllGoal::per_asset ? !acquired : due.frame.empty();
            };
            if (kind == DtsHdKind::mix) {
                // Advance every buffer, including assets that are already
                // producing frames while another is still accumulating data.
                if (!presentation || *presentation >= unit.hd.presentation_count)
                    throw ooa::dts::FileError({}, "unsupported_dts_exss_presentation",
                                              ooa::dts::FileError::Kind::unsupported);
                const auto mask = unit.hd.presentations[*presentation].asset_masks[0];
                if (std::popcount(mask) < 2)
                    throw ooa::dts::FileError({}, "DTS-HD mixing requires a multi-asset programme",
                                              ooa::dts::FileError::Kind::unsupported);
                if (!mix_rate) mix_rate = probe ? probe->sample_rate() : dts_hd_unit(bytes, presentation).rate;
                // Keep the XLL queue on its physical clock even when a
                // standalone or Core-backed track leaves the programme.
                // Only selected assets participate in the readiness test.
                auto buffered = mask;
                for (const auto &asset : std::span(unit.hd.assets).first(unit.hd.asset_count)) {
                    const auto bit = 1u << asset.index;
                    using enum ooa::DtsHdComponentKind;
                    if ((mask & bit) || !(asset.component_mask & static_cast<unsigned>(xll))) continue;
                    auto part = unit;
                    if (!ooa::dts::ExssSelection::select_asset(part, bytes, asset.index).empty()) continue;
                    auto &timing = timings[asset.index];
                    try {
                        timing.buffer.select(part.asset(), bytes.subspan(part.exss_offset));
                        timing.acquired = false;
                        timing.inactive = true;
                        buffered |= bit;
                    } catch (std::string_view) {
                        // The reader diagnoses interrupted history on re-entry.
                        timing = {};
                    }
                }
                for (auto left = buffered_assets & ~buffered; left; left &= left - 1)
                    timings[std::countr_zero(left)] = {};
                buffered_assets = buffered;
                mixed_xll(unit, bytes, mask, acquire);
                if (!frames) throw ooa::dts::FileError({}, "XLL start requires an active XLL asset",
                                                       ooa::dts::FileError::Kind::unsupported);
                start.kind = DtsHdKind::mix;
            } else {
                if (const auto error = selection.apply(unit, bytes); !error.empty())
                    throw ooa::dts::FileError({}, error, ooa::dts::framing_kind(error));
                const auto &component = unit.asset().components[0];
                if (!(unit.asset().component_mask & static_cast<unsigned>(ooa::DtsHdComponentKind::xll)))
                    throw ooa::dts::FileError({}, "expected an XLL presentation",
                                              ooa::dts::FileError::Kind::unsupported);
                acquire(unit);
                if (!waiting) {
                    start.kind = xll_kind(unit.asset());
                    start.inside_core = component.kind == ooa::DtsHdComponentKind::core && !component.sync_present;
                }
            }
            if (!waiting) return start;
            start.audible |= !probe || !probe->windows().empty();
            start.samples += *frames;
            start.bytes += bytes.size();
            ++start.units;
            if (max_preroll && start.samples > *max_preroll) return {};
        }
    } catch (std::string_view error) {
        throw std::runtime_error(std::string(error));
    }
#else
    throw std::runtime_error("DTS-HD containers require OOA_BUILD_STREAMS=ON");
#endif
}

unsigned dts_group_aus(const ooa_api_v1 &api, const ooa_dts_info &dts) {
    return api.abi_minor >= 46 &&
           dts.written_size >= offsetof(ooa_dts_info, exss_core_aus) + sizeof(dts.exss_core_aus)
               ? dts.exss_core_aus : 0;
}

std::optional<unsigned> dts_mix_lookahead(const ooa_api_v1 &api, const ooa_dts_info &dts) {
    if (api.abi_minor >= 49 && dts.profile == OOA_DTS_EXSS_MIX &&
        dts.written_size >= offsetof(ooa_dts_info, exss_mix_lookahead_samples) + sizeof(dts.exss_mix_lookahead_samples))
        return dts.exss_mix_lookahead_samples;
    return {};
}

static int64_t hd_file_boundary(const ooa::dts::HdFilePresentation &file, uint64_t sample, unsigned rate) {
    return ooa::time::rescale(static_cast<int64_t>(sample), rate, file.rate, ooa::time::Round::up);
}

Window hd_file_window(const ooa::dts::HdFilePresentation &file, unsigned rate) {
    // Keep sample instants in [delay, delay + original length), including
    // when the compatible Core runs at a fraction of the presentation rate.
    return {hd_file_boundary(file, file.delay, rate), hd_file_boundary(file, file.delay + file.samples, rate)};
}

void check_hd_file_frame(const ooa::dts::HdFilePresentation &file, const ooa_frame_info &frame, unsigned aus) {
    if (uint64_t{frame.sample_count} * file.rate !=
        uint64_t{file.samples_per_unit} * frame.sample_rate * std::max(1u, aus))
        throw ooa::dts::FileError(frame.source_byte_offset, "DTS-HD duration disagrees with AUPR-HDR");
}

uint64_t DtsBranchTimeline::locate(unsigned entry) const {
    if (entry >= points.size()) throw std::out_of_range("no BRANCHPT entry " + std::to_string(entry));
    const auto at = hd_file_boundary(timing, uint64_t{points[entry].frame} * timing.samples_per_unit, rate);
    return std::clamp(at, cut.begin, cut.end) - cut.begin;
}

DtsBranchTimeline DtsHdPlayback::timeline() const {
    const auto &timing = file_presentation();
    auto cut = hd_file_window(timing, file_rate);
    cut.begin = std::max(cut.begin, xll_start.samples);
    return {timing, branch_points, file_rate, cut, xll_start.samples};
}

DtsHdUnit DtsHdPlayback::select_hd_file(std::span<const uint8_t> first) {
    // File programme zero also exists on Core-only streams with no ExSS.
    auto unit = dts_hd_unit(first, hd_file->count > 1 ? exss_presentation : std::nullopt);
    if (hd_file->count == 1) {
        if (!unit.presentations) exss_presentation.reset();
        if (unit.requires_presentation()) exss_presentation = 0;
        if (exss_presentation) unit = dts_hd_unit(first, 0);
    }
    return unit;
}

void DtsHdPlayback::prepare_hd_file(const std::filesystem::path &path, DtsHdUnit &unit, DtsHdKind kind,
                                    bool catalogue, DtsXllStart start) {
    unit.resolve_core(path, {}, exss_presentation, kind);
    file_rate = kind == DtsHdKind::objects ? 48000 : unit.output_rate(kind);
    const auto window = hd_file_window(file_presentation(), file_rate);
    const bool pending = unit.kind == DtsHdKind::pending_xll &&
                         (kind == DtsHdKind::objects || kind == DtsHdKind::fixed_heights ||
                          kind == DtsHdKind::ma || kind == DtsHdKind::native_auto);
    const bool probe_full = start_at_xll || pending || unit.needs_xll_preroll(kind);
    // A compatible mix can play even if its XLL assets never become ready
    // together. Only seek a common start within the encoder delay.
    const bool trimmed_mix = kind == DtsHdKind::mix && unit.buffered_xll && window.begin > 0;
    if (probe_full || trimmed_mix) {
        if (!start.units)
            start = first_xll_presentation(path, {}, exss_presentation, kind, DtsXllGoal::common_start,
                                           probe_full ? std::nullopt : std::optional{window.begin});
        start.audible = start.samples > window.begin;
        // Preserve audible compatible audio unless an explicit start is
        // required. A fully trimmed Core must not configure the scene renderer.
        if (start_at_xll || !start.audible || unit.needs_xll_preroll(kind, &start)) {
            if (start.audible && !start_at_xll && !catalogue)
                throw ooa::dts::FileError(hd_file->offset, "DTS-HD presentation requires an explicit XLL start",
                                          ooa::dts::FileError::Kind::unsupported);
            xll_start = start;
        }
    }
    if (window.end <= std::max(window.begin, xll_start.samples))
        throw ooa::dts::FileError(hd_file->offset, "DTS-HD presentation has no samples after preroll",
                                  ooa::dts::FileError::Kind::unsupported);
}

ooa_dts_config DtsHdPlayback::hd_reader(uint32_t profile, bool resample_mix) const {
    ooa_dts_config config{};
    config.struct_size = sizeof(config);
    config.input_mode = OOA_ACCESS_UNIT;
    config.presentation = profile;
    config.start_sample = xll_start.samples;
    config.source_byte_offset = xll_start.bytes;
    if (hd_file) config.source_byte_offset += hd_file->offset;
    if (exss_presentation) {
        const auto kind = dts_hd_kind(profile);
        if (kind == DtsHdKind::express) {
            config.required_flags = OOA_DTS_SELECT_EXPRESS_PRESENTATION;
            config.express_presentation = *exss_presentation;
        } else {
            config.required_flags = OOA_DTS_SELECT_EXSS_PRESENTATION;
            config.exss_presentation = *exss_presentation;
            if (kind == DtsHdKind::mix && resample_mix)
                config.required_flags |= OOA_DTS_EXSS_MIX_RESAMPLE;
            if (mix_drc_percent) {
                config.required_flags |= OOA_DTS_EXSS_MIX_DRC_PERCENT;
                config.exss_mix_drc_percent = *mix_drc_percent;
            }
        }
    }
    return config;
}

#ifdef OOA_CLI_DTS
ooa::DtsHdSeekIndex DtsHdPlayback::index_raw_hd(const ooa_api_v1 &api, std::ifstream &source,
                                                 const std::filesystem::path &path, const ooa_dts_config &reader,
                                                 ooa_render_config config, std::optional<unsigned> *mix_lookahead) const {
    const auto kind = dts_hd_kind(reader.presentation);
    const auto delivered = [&](const ooa_frame_info &frame, const ooa_dts_info &dts) {
        if (mix_lookahead && !*mix_lookahead) *mix_lookahead = dts_mix_lookahead(api, dts);
        if (hd_file) check_hd_file_frame(file_presentation(), frame, dts_group_aus(api, dts));
    };
    const auto discard = [](const auto&...) {};
    DtsRawInput raw(source, hd_file);
    auto packet = raw.next();
    if (packet.unit.empty()) throw std::runtime_error("DTS-HD input produced no frames");
    if (hd_file) config.sample_rate = file_rate;
    else if (kind == DtsHdKind::objects) config.sample_rate = 48000;
    else {
        const auto unit = dts_hd_unit(packet.unit, exss_presentation);
        config.sample_rate = unit.needs_core_clock(kind) ? first_core_format(path, {}, exss_presentation).rate
                                                        : unit.output_rate(kind);
    }
    ooa::DtsHdSeekIndex index(api, config, reader, interval, max_checkpoints);
    auto leading = xll_start.units;
    do {
        if (leading) {
            index.preroll(packet.byte_offset, packet.unit);
            --leading;
        } else if (hd_file || (kind == DtsHdKind::mix && mix_lookahead && !*mix_lookahead))
            index.append(packet.byte_offset, packet.unit, discard, delivered);
        else index.append(packet.byte_offset, packet.unit);
        packet = raw.next();
    } while (!packet.unit.empty());
    index.finish(discard, delivered);
    if (!index.decoded_frames()) throw std::runtime_error("DTS-HD input produced no frames");
    return index;
}

void read_dts_at(std::ifstream &source, uint64_t offset, std::span<uint8_t> bytes) {
    source.seekg(static_cast<std::streamoff>(offset));
    if (!source.read(reinterpret_cast<char *>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
        throw ooa::dts::FileError(offset, "short DTS seek read", ooa::dts::FileError::Kind::io);
}
#endif

DtsHdInput::DtsHdInput(const std::filesystem::path &path, std::optional<unsigned> stream,
                       std::optional<unsigned> presentation, std::optional<DtsHdKind> selected)
    : input_(path, stream,
             [this, &path, stream, presentation, selected](std::span<const uint8_t> first,
                                                           const ooa::container::AudioTrack &track, bool movie) {
                 const auto unit = inspect(first, 0, 0, presentation, &track);
                 if (!unit.rate) throw std::runtime_error("missing initial DTS-HD static fields");
                 // A standalone Core can advertise its base clock with
                 // embedded X96. ExSS tracks declare the asset clock even
                 // when this reader explicitly selects compatible Core.
                 if (!unit.requires_presentation() && !matches_track_rate(track, unit.rate) &&
                     !(unit.core_clock && unit.core_rate == track.sample_rate))
                     throw std::runtime_error("DTS-HD access unit disagrees with the track sample rate");
                 const auto kind = selected.value_or(unit.kind);
                 initial_ = unit;
                 initial_.resolve_core(path, stream, presentation, kind);
                 const auto hz = initial_.output_rate(kind);
                 const auto ticks = uint64_t{unit.frames} * hz;
                 if (ticks % unit.rate) throw std::runtime_error("DTS-HD duration is not an integral number of samples");
                 const auto count = static_cast<unsigned>(ticks / unit.rate);
                 const TimedAudioInput::AuClock clock{hz, count};
                 if (movie && !track.quicktime_frames_per_packet) check_iso_description(track, unit, clock);
                 return clock;
             }, PacketCounter{intervals_}) {}

std::span<const uint8_t> DtsHdInput::next() {
    if (remaining_.empty()) {
        elementary_ += packet_.size();
        packet_ = remaining_ = input_.next();
        if (packet_.empty()) {
            offset_ = 0;
            return {};
        }
        ++packets_;
    }
    offset_ = packet_.size() - remaining_.size();
    const auto [bytes, frames] = intervals_.front();
    intervals_.pop_front();
    const auto au = remaining_.first(bytes);
    remaining_ = remaining_.subspan(bytes);
    windows_.clear();
    frames_ = frames;
    for (auto left = frames_; left;) {
        const auto slice = input_.take(left);
        if (slice.keep) windows_.push_back({samples_, samples_ + slice.frames});
        left -= slice.frames;
        samples_ += slice.frames;
    }
    return au;
}

std::span<const uint8_t> DtsHdInput::retry() {
    if (!pending_.empty()) windows_ = std::move(pending_.back().windows);
    pending_.clear();
    return packet_.subspan(offset_, packet_.size() - remaining_.size() - offset_);
}

void DtsHdInput::queue_current() {
    pending_.push_back({{source_offset(), packets_ - 1, offset_, input_.packet_position(), input_.packet_pts()},
                        elementary_ + offset_, frames_, std::move(windows_)});
}

DtsHdInput::Origin DtsHdInput::deliver(const ooa_frame_info &info, unsigned aus, bool probe_clock) {
    aus = std::max(1u, aus);
    if (aus > pending_.size()) throw std::runtime_error("decoded DTS-HD frame exceeds queued access units");
    const auto first = pending_.front().origin;
    unsigned frames{};
    for (unsigned i = 0; i < aus; ++i) {
        auto &part = pending_.front();
        frames += part.frames;
        if (!i) windows_ = std::move(part.windows);
        else windows_.insert(windows_.end(), part.windows.begin(), part.windows.end());
        pending_.pop_front();
    }
    // A catalogue probe can use the directory clock instead of the
    // selected asset clock. The elapsed time must still agree exactly.
    if (uint64_t{info.sample_count} * sample_rate() != uint64_t{frames} * info.sample_rate ||
        (!probe_clock && info.sample_rate != sample_rate()))
        throw std::runtime_error("decoded DTS-HD frame disagrees with track clock");
    return first;
}

std::optional<uint64_t> DtsHdInput::map_byte(uint64_t byte) const {
    for (auto it = pending_.rbegin(); it != pending_.rend(); ++it)
        if (it->byte <= byte) return it->origin.source + (byte - it->byte);
    return {};
}

uint64_t DtsHdInput::source_offset() const {
    if (input_.matroska()) return elementary_ + offset_;
    return static_cast<uint64_t>(input_.packet_position()) + offset_;
}
} // namespace cli
