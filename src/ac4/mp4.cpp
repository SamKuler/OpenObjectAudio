// SPDX-License-Identifier: Apache-2.0
#include "mp4.hpp"
#include "frame_clock.hpp"

#include <ooa/bit_reader.hpp>

#include <algorithm>
#include <array>
#include <utility>

namespace ooa::ac4 {
namespace {
using namespace mp4;

// The DSI describes the track and presentation clocks. Per-frame
// substream directories come from the TOC.
class Dsi {
    BitReader bits;
    std::uint64_t base;

    std::uint64_t offset() const { return base + bits.position() / 8; }
    unsigned get(unsigned width) {
        std::uint64_t value{};
        if (!bits.read(width, value)) invalid(offset(), "truncated AC-4 DSI field");
        return static_cast<unsigned>(value);
    }
    void skip(unsigned width) {
        if (!bits.skip(width)) invalid(offset(), "truncated AC-4 DSI payload");
    }

    std::optional<unsigned> content() {
        if (!get(1)) return {};
        const auto classifier = get(3);
        if (get(1)) skip(8 * get(6)); // language tag
        return classifier;
    }

    // TS 103 190-1, E.4b.
    void substream() {
        const auto mode = get(5);
        skip(2);
        if (get(1)) skip(5); // bitrate indicator
        if (mode >= 7 && mode <= 10) skip(1);
        content();
    }

    // TS 103 190-1, E.4a. DSI v1 moves the presentation version to
    // the envelope and uses configuration 31 for the single-stream case.
    Mp4Config::Presentation presentation_v0(bool envelope) {
        Mp4Config::Presentation p;
        bool single = !envelope && get(1);
        const auto config = get(5);
        p.config = config;
        if (envelope) single = config == 31;
        else skip(5);
        if (config != 6) {
            p.md_compat = get(3);
            if (get(1)) p.id = get(5);
            p.factor = 1u << get(2);
            skip(5 + 10); // EMDF
            if (envelope) skip(24); // channel groups
            if (single) {
                substream();
            } else {
                skip(1); // b_hsf_ext
                constexpr std::array<unsigned, 6> counts{2, 2, 2, 3, 3, 1};
                if (config < counts.size()) {
                    for (unsigned i = 0; i < counts[config]; ++i) substream();
                } else {
                    skip(8 * get(7));
                }
            }
            skip(1); // b_pre_virtualized
        }
        if (config == 6 || get(1)) skip(15 * get(7)); // additional EMDF substreams
        (void)bits.align_to_byte();
        return p;
    }

    // TS 103 190-2, E.11.1.
    Mp4Config::Group group() {
        Mp4Config::Group g;
        g.present = get(1);
        g.hsf = get(1);
        g.channels = get(1);
        g.count = get(8);
        for (unsigned i = 0; i < g.count; ++i) {
            auto& s = g.substreams.emplace_back();
            s.rate_shift = get(2);
            if (get(1)) skip(5); // bitrate indicator
            if (g.channels) {
                skip(6);
                s.channel_groups = get(18);
            } else {
                s.ajoc = get(1);
                if (s.ajoc) {
                    s.static_downmix = get(1);
                    if (!s.static_downmix) s.downmix = 1 + get(4);
                    s.upmix = 1 + get(6);
                }
                s.bed = get(1);
                s.dynamic = get(1);
                s.isf = get(1);
                skip(1); // reserved
            }
        }
        g.content_classifier = content();
        return g;
    }

    // TS 103 190-2, E.10.1 and E.12.1.
    Mp4Config::Presentation presentation_v1(unsigned rate) {
        Mp4Config::Presentation p;
        const auto config = get(5);
        p.config = config;
        if (config != 6) {
            p.md_compat = get(3);
            if (get(1)) p.id = get(5);
            // Tables E.12–13 encode powers of two. §6.2.1.4 only
            // signals fractions for presentations with factor 1.
            const auto max_factor = (rate >= 2 && rate <= 4) ? 4u :
                                    (rate <= 1 || (rate >= 7 && rate <= 9)) ? 2u : 1u;
            const auto clock_offset = offset();
            p.factor = 1u << get(2);
            p.fraction = 1u << get(2);
            if (p.factor > max_factor || (p.factor > 1 && p.fraction > 1) ||
                FrameClock::audio_rate_index(rate, p.fraction) == UINT32_MAX)
                invalid(clock_offset, "invalid AC-4 DSI presentation clock");
            skip(5 + 10); // EMDF
            if (get(1)) {
                const auto mode = get(5);
                p.channel_mode = mode;
                if (mode >= 11 && mode <= 14) skip(3);
                skip(6);
                p.channel_groups = get(18);
            }
            p.core_differs = get(1);
            if (p.core_differs && get(1)) p.core_mode = get(2) + 3; // Table E.14
            if (get(1)) {
                p.enabled = get(1);
                skip(8 * get(8)); // presentation filter
            }
            if (config == 31) {
                p.groups.push_back(group());
            } else {
                p.multi_pid = get(1);
                if (config > 5) {
                    skip(8 * get(7));
                } else {
                    const auto count = config == 5 ? get(3) + 2 : (config < 3 ? 2u : 3u);
                    for (unsigned i = 0; i < count; ++i) p.groups.push_back(group());
                }
            }
            skip(1); // b_pre_virtualized
        }
        if (config == 6 || get(1)) skip(15 * get(7));
        if (get(1)) skip(66); // presentation bitrate
        if (get(1)) {
            (void)bits.align_to_byte();
            skip(8 * get(16)); // presentation name
            skip(11 * get(5)); // alternative targets
        }
        (void)bits.align_to_byte();
        if (bits.remaining_bits()) {
            skip(6);
            if (get(1)) {
                // Table E.11: the extension overrides the short ID.
                // b_presentation_id must still agree with the TOC.
                p.valid_id = p.id.has_value();
                p.id = get(9);
            } else skip(1);
        }
        return p;
    }

public:
    explicit Dsi(const Box& box) : bits(box.body), base(box.body_offset) {}

    Mp4Config parse() {
        Mp4Config config;
        config.dsi_version = get(3);
        if (config.dsi_version > 1) fail(Issue::unsupported, base, "unsupported AC-4 DSI version");
        config.bitstream_version = get(7);
        if (config.bitstream_version > 2) fail(Issue::unsupported, base, "unsupported AC-4 bitstream version");
        config.sample_rate = get(1) ? 48000 : 44100;
        config.frame_rate_index = get(4);
        config.presentations = get(9);
        if (config.dsi_version == 0) {
            for (unsigned i = 0; i < config.presentations; ++i) presentation_v0(false);
        } else {
            // TS 103 190-2, E.6.1. pres_bytes includes the skip area and
            // allows a directory reader to pass over unknown presentations.
            if (config.bitstream_version > 1 && get(1)) {
                skip(16); // short_program_id
                if (get(1)) skip(128); // program_uuid
            }
            skip(66); // ac4_bitrate_dsi
            (void)bits.align_to_byte();
            for (unsigned i = 0; i < config.presentations; ++i) {
                const auto version = get(8);
                auto length = get(8);
                if (length == 255) length += get(16);
                // A short record must never consume the following one.
                auto entry = *this;
                if (!entry.bits.limit(8 * length)) invalid(offset(), "truncated AC-4 DSI presentation");
                if (version <= 1) {
                    auto p = version ? entry.presentation_v1(config.frame_rate_index) : entry.presentation_v0(true);
                    p.index = i;
                    p.version = version;
                    config.v1_programs.push_back(std::move(p));
                }
                skip(8 * length);
            }
            std::ranges::sort(config.v1_programs, {}, &Mp4Config::Presentation::id);
        }
        if (bits.remaining_bits()) invalid(offset(), "data after AC-4 DSI");
        return config;
    }
};

bool matches_channels(unsigned mode, unsigned mask) {
    const auto expected = channel_mask(mode);
    return mask == expected || mask == (expected & ~lfe_bit);
}

// TS 103 190-1 and -2, Table E.1. At 29.97 fps the alternative 48 kHz
// media clock carries variable deltas; preserve them from stts or trun.
constexpr std::array<unsigned, 14> ticks{
    2002, 2000, 1920, 8008, 1600, 1001, 1000, 960, 4004, 800, 480, 2002, 400, 2048
};

struct Ac4Format : CodedAudio {
    using File = Mp4File;
    using Track = Mp4Track;
    static constexpr auto composition_error = "composition offsets in an AC-4 track";

    static bool selected(const File& file) { return file.ac4_entry_seen; }
    static bool select(File& file, Mp4Summary& summary, const std::vector<Box>& entries) {
        summary.ac4 = find(entries, code("ac-4")) != nullptr;
        file.ac4_entry_seen |= summary.ac4;
        return summary.ac4;
    }

    static void configure(Track& track, const Mp4Summary& summary, const std::vector<Box>& info,
                          const std::vector<Box>& entries) {
        const auto boxes = audio_boxes(summary, info, entries, "AC-4");
        const auto& entry = entries.front();
        if (std::ranges::count(boxes, code("dac4"), &Box::type) != 1)
            invalid(entry.offset, "expected one dac4 box");
        const auto& dac4 = *find(boxes, code("dac4"));
        auto config = Dsi(dac4).parse();
        const auto rate = config.frame_rate_index;
        if (rate >= ticks.size() || (config.sample_rate == 44100 && rate != 13))
            invalid(dac4.offset, "reserved AC-4 frame rate");
        const auto clock = rate == 8 || rate == 11 || (rate == 3 && track.timescale != 48000)
                               ? 240000 : config.sample_rate;
        if (track.timescale != clock) invalid(entry.offset, "AC-4 timescale disagrees with dac4");
        track.entries.push_back(std::move(config));
    }

    void validate(const Track& track, const Sample& sample) const {
        if (!sample.size) invalid(sample.offset, "empty AC-4 sample");
        if (sample.size > 0xffffff) fail(Issue::unsupported, sample.offset, "AC-4 sample exceeds 24-bit size");
        media_extent(media, sample, "AC-4");
        const auto rate = track.entries.front().frame_rate_index;
        const bool valid_duration = rate == 3 && track.timescale == 48000
                                        ? sample.duration == 1601 || sample.duration == 1602
                                        : sample.duration == ticks[rate];
        if (!valid_duration) invalid(sample.offset, "AC-4 sample duration disagrees with dac4");
    }

    static void finish(File& file) {
        if (selected(file) && !file.movie_timescale) invalid(0, "empty movie timescale");
    }
};
} // namespace

Mp4File read_mp4(std::uint64_t size, const ReadAt& read) {
    return mp4::read_index<Ac4Format>(size, read, {});
}

PresentationSelection select_presentation(const Mp4Config& config, const Ac4Inspection& info,
                                          std::optional<unsigned> index, std::optional<unsigned> id,
                                          bool validate_assignment) noexcept {
    // Part 1 E.4 uses the TOC directly. Part 2 E.6.1 requires selection
    // from DSI v1 even when the TOC offers additional presentations.
    if (config.dsi_version == 0) return select_presentation(info, index, id);
    if (!index && !id) {
        // Legacy tracks may omit the DSI directory entirely. A populated
        // directory also constrains playback of a single presentation.
        const auto only = select_presentation(info, index, id);
        if (!only.error.empty() || !config.presentations) return only;
        id = info.programs[only.index].id;
        if (!id) index = 0;
    }
    const auto& programs = config.v1_programs;
    if (index) {
        const auto it = std::ranges::find(programs, *index, &Mp4Config::Presentation::index);
        if (it == programs.end()) return {.error = "unsupported AC-4 DSI presentation index"};
        id = it->id;
        if (!id && config.presentations != 1)
            return {.error = "unsupported ambiguous AC-4 DSI presentation without ID"};
    }
    const auto matches = std::ranges::equal_range(programs, id, {}, &Mp4Config::Presentation::id);
    if (matches.empty()) return {.error = "unsupported missing AC-4 presentation ID in dac4"};
    if (matches.size() != 1) return {.error = "unsupported ambiguous AC-4 presentation ID in dac4"};
    const auto& selected = matches.front();
    if (!selected.valid_id) return {.error = "unsupported AC-4 DSI extended ID without presentation ID"};
    if (!selected.enabled) return {.error = "unsupported disabled AC-4 DSI presentation"};
    if (selected.config == 6) return {.error = "unsupported AC-4 DSI presentation containing only EMDF"};

    // An anonymous DSI singleton requires an anonymous TOC singleton.
    const auto toc = select_presentation(info, std::nullopt, id);
    if (!toc.error.empty()) return toc;
    const auto& p = info.programs[toc.index];
    if (!id && p.id) return {.error = "unsupported AC-4 DSI presentation without matching TOC ID"};
    if (selected.version != p.version || selected.config != p.config.value_or(31) ||
        selected.md_compat != p.md_compat || selected.multi_pid != p.multi_pid ||
        (p.version == 0 && selected.factor != p.rate_factor))
        return {.error = "AC-4 presentation disagrees with dac4"};
    if (selected.version == 1 && selected.groups.size() != p.groups.size())
        return {.error = "AC-4 group count disagrees with dac4"};
    if (selected.groups.size() == 2) {
        const auto& a = info.groups[p.groups[0]].audio;
        const auto& b = info.groups[p.groups[1]].audio;
        if (a.size() == 1 && b.size() == 1) {
            const auto mode = presentation_channel_mode(a.front(), b.front());
            if (mode && (selected.channel_mode != mode || !matches_channels(*mode, selected.channel_groups)))
                return {.error = "AC-4 presentation channels disagree with dac4"};
        }
    }
    ObjectPresentation signals;
    for (std::size_t i = 0; i < selected.groups.size(); ++i) {
        // Annex E, Table E.15. Group order follows this presentation's
        // references, independently of TOC group numbers and physical slots.
        const auto& g = selected.groups[i];
        const auto& group = info.groups[p.groups[i]];
        if (selected.config == 5 && g.content_classifier != group.content_classifier)
            return {.error = "AC-4 content classifier disagrees with dac4"};
        if (g.count != group.audio.size()) return {.error = "AC-4 group width disagrees with dac4"};
        // E.10 and §6.3.3.1.27. An object-coded group has no presentation
        // channel mode, regardless of its width. A single bed sets it exactly.
        const auto first_mode = group.audio.front().channel_mode;
        const bool single = selected.groups.size() == 1;
        if ((!first_mode || (single && g.count == 1)) && selected.channel_mode != first_mode)
            return {.error = "AC-4 presentation channel mode disagrees with dac4"};
        if (g.count == 1 && first_mode && *first_mode <= 10) {
            const auto& s = g.substreams.front();
            if ((single && !matches_channels(*first_mode, selected.channel_groups)) ||
                !matches_channels(*first_mode, s.channel_groups))
                return {.error = "AC-4 channel groups disagree with dac4"};
        }
        // Every entry describes the substream at the same declaration
        // position, including the second and later object substreams.
        for (std::size_t k = 0; k < g.count; ++k) {
            const auto& audio = group.audio[k];
            const auto& s = g.substreams[k];
            signals.add(audio);
            if ((config.sample_rate << s.rate_shift) != audio.sample_rate)
                return {.error = "AC-4 substream sampling rate disagrees with dac4"};
            // Table E.15 describes the A-JOC upmix, independently of
            // any bed or ISF assignment in the adaptive downmix.
            const bool direct = !audio.channel_mode && !audio.ajoc;
            if (g.present != audio.substream_index.has_value() || g.hsf != audio.hsf_substream.has_value() ||
                g.channels != audio.channel_mode.has_value() || s.ajoc != audio.ajoc ||
                (s.ajoc && (s.static_downmix != audio.ajoc_static_downmix ||
                            s.upmix != audio.object_count - audio.lfe ||
                            (!s.static_downmix && s.downmix != audio.ajoc_downmix_count - audio.lfe))) ||
                (direct && s.dynamic != audio.dynamic_objects))
                return {.error = "AC-4 substream coding disagrees with dac4"};
            if (direct && (audio.dynamic_objects || validate_assignment)) {
                // Table E.15 describes each member, including continuations.
                const auto& a = audio.direct_assignment;
                if (s.bed != a.is_bed() || s.isf != a.is_isf())
                    return {.error = "AC-4 substream coding disagrees with dac4"};
            }
            if (s.ajoc && (audio.ajoc_dynamic_only || validate_assignment)) {
                // §6.3.2.8.2 counts the dedicated LFE among dynamic objects.
                // The static count only covers full-band reconstruction rows.
                const auto& assignment = audio.ajoc_upmix_assignment;
                if (s.bed != assignment.is_bed() || s.isf != (assignment.kind == Ac4AjocAssignment::Kind::isf) ||
                    s.dynamic != (audio.object_count > audio.ajoc_upmix_static_count))
                    return {.error = "AC-4 substream coding disagrees with dac4"};
            }
        }
    }
    // E.10.2 Tables E.11 and E.14. Direct objects suppress a channel
    // core. A SIMPLE channel group leaves the static A-JOC core intact.
    if ((signals.rows || (signals.direct && selected.groups.size() > 1)) &&
        (!selected.core_differs || selected.core_mode != signals.core_mode()))
        return {.error = "AC-4 object presentation core disagrees with dac4"};
    return toc;
}

Mp4Result read_sample(const Mp4Track& track, const Mp4Sample& sample,
                      const ReadAt& read, std::vector<std::uint8_t>& framed,
                      Ac4Inspection& info, bool detailed) {
    info = {};
    const auto n = sample.size;
    const unsigned header = n < 0xffff ? 4 : 7;
    framed.resize(header + n);
    framed[0] = 0xac;
    framed[1] = 0x40;
    if (header == 7) {
        framed[2] = framed[3] = 0xff;
        framed[4] = static_cast<std::uint8_t>(n >> 16);
    }
    framed[header - 2] = static_cast<std::uint8_t>(n >> 8);
    framed[header - 1] = static_cast<std::uint8_t>(n);
    if (!read(sample.offset, std::span(framed).subspan(header)))
        return {Mp4Result::Status::read_error, sample.offset, "cannot read AC-4 sample"};
    if (detailed) info = inspect_ac4_frame(framed, true);
    else static_cast<Ac4Result&>(info) = probe_ac4_frame(framed, true);
    if (info.status != Ac4Status::frame_ready)
        return {Mp4Result::Status::invalid_data, sample.offset, std::string(info.error)};
    const auto& frame = info.frame;
    const auto& config = track.entries.front();
    // TS 103 190-2 E.6.1 permits different presentation counts in DSI v1 and TOC.
    if (frame.bitstream_version != config.bitstream_version || frame.sample_rate != config.sample_rate ||
        frame.frame_rate_index != config.frame_rate_index ||
        (config.dsi_version == 0 && frame.presentations != config.presentations))
        return {Mp4Result::Status::invalid_data, sample.offset, "AC-4 TOC disagrees with dac4"};
    // E.6.1 also allows different orders. Embedded v1 presentations
    // use the inner ID and clock just like v1 entries in a v2 TOC.
    // Anonymous matching needs a singleton in each directory.
    for (const auto& p : info.programs) {
        if (p.version != 1 || p.config == 6 ||
            (!p.id && (frame.presentations != 1 || config.presentations != 1))) continue;
        for (const auto& dsi : std::ranges::equal_range(config.v1_programs, p.id, {}, &Mp4Config::Presentation::id))
            if (dsi.version == 1 && dsi.config != 6 &&
                (dsi.factor != p.rate_factor || dsi.fraction != p.rate_fraction))
                return {Mp4Result::Status::invalid_data, sample.offset, "AC-4 presentation clock disagrees with dac4"};
    }
    if (sample.sync != frame.iframe_global)
        return {Mp4Result::Status::invalid_data, sample.offset, "AC-4 sync flag disagrees with TOC"};
    return {};
}
} // namespace ooa::ac4
