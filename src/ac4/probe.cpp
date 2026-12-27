// SPDX-License-Identifier: Apache-2.0
#include <ooa/ac4_probe.hpp>

#include "fields.hpp"
#include "frame_clock.hpp"
#include "../audio_math.hpp"
#include "../oamd_isf_format.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <numeric>
#include <tuple>
#include <utility>

namespace ooa {
namespace {

using ac4::variable_bits;

// Tables 83 and 84. Index 13 advances by 2048 base samples at either frequency.
struct Rate { unsigned num, den; };
constexpr std::array<Rate, 14> rates_48k{{
    {24000, 1001}, {24, 1}, {25, 1}, {30000, 1001}, {30, 1}, {48000, 1001}, {48, 1},
    {50, 1}, {60000, 1001}, {60, 1}, {100, 1}, {120000, 1001}, {120, 1}, {375, 16}
}};

} // namespace

// TS 103 190-1 §4.2.3.1 and TS 103 190-2 §6.2.1.1 share this prefix.
std::string_view ac4::read_timing(BitReader& bits, Ac4Frame& frame) noexcept {
    std::uint64_t version{}, sequence{}, has_wait{}, wait{};
    if (!bits.read(2, version)) return "truncated AC-4 version";
    if (version == 3) return "unsupported AC-4 bitstream version";
    frame.bitstream_version = static_cast<unsigned>(version);
    if (!bits.read(10, sequence) || !bits.read(1, has_wait) ||
        (has_wait && (!bits.read(3, wait) || (wait && !bits.skip(2)))))
        return "truncated AC-4 frame timing";
    if (sequence > 1020) return "invalid AC-4 sequence counter";
    frame.sequence_counter = static_cast<unsigned>(sequence);

    std::uint64_t fs{}, index{}, iframe{};
    if (!bits.read(1, fs) || !bits.read(4, index) || !bits.read(1, iframe))
        return "truncated AC-4 frame information";
    if (index >= rates_48k.size() || (!fs && index != 13))
        return "reserved AC-4 frame rate";
    const Rate rate = fs ? rates_48k[index] : Rate{11025, 512};
    frame.sample_rate = fs ? 48000 : 44100;
    frame.frame_rate_index = static_cast<unsigned>(index);
    frame.frame_rate_num = rate.num;
    frame.frame_rate_den = rate.den;
    frame.iframe_global = iframe != 0;

    return {};
}

namespace {
std::string_view read_toc_prefix(BitReader& bits, Ac4Frame& frame) noexcept {
    if (const auto error = ac4::read_timing(bits, frame); !error.empty()) return error;
    std::uint64_t single{};
    if (!bits.read(1, single)) return "truncated AC-4 frame information";
    if (single) {
        frame.presentations = 1;
    } else {
        std::uint64_t more{};
        if (!bits.read(1, more) || (more && !variable_bits(bits, 2, 2, frame.presentations)))
            return "invalid AC-4 presentation count";
    }
    std::uint64_t has_base{}, base_minus_one{};
    if (!bits.read(1, has_base)) return "truncated AC-4 payload base flag";
    if (has_base) {
        if (!bits.read(5, base_minus_one)) return "truncated AC-4 payload base";
        frame.payload_base = static_cast<unsigned>(base_minus_one + 1);
        if (frame.payload_base == 32 && !variable_bits(bits, 3, 32, frame.payload_base))
            return "invalid AC-4 payload base extension";
    }

    // Even the short config-6 branch needs 5 config/version bits, 2 count
    // bits and a 10-bit emdf_info. The smallest substream index table is
    // 3 bits. Version 2 also carries b_program_id before the presentations.
    const auto minimum = 17ULL * frame.presentations + 3 + (frame.bitstream_version == 2) + 8ULL * frame.payload_base;
    if (minimum > bits.remaining_bits()) return "AC-4 TOC declarations exceed frame size";
    return {};
}

Ac4Result read_frame(std::span<const std::uint8_t> bytes, bool at_end, BitReader& bits) noexcept {
    const auto incomplete = [at_end](std::size_t required) {
        return at_end ? Ac4Result{Ac4Status::error, 0, 0, "truncated AC-4 sync frame"}
                      : Ac4Result{Ac4Status::need_input, 0, required};
    };
    if (bytes.empty() && at_end) return {Ac4Status::end};
    if ((!bytes.empty() && bytes[0] != 0xac) ||
        (bytes.size() >= 2 && bytes[1] != 0x40 && bytes[1] != 0x41))
        return {Ac4Status::error, 0, 0, "invalid AC-4 sync word"};
    if (bytes.size() < 4) return incomplete(4);

    Ac4Frame frame;
    frame.crc_present = bytes[1] == 0x41;
    std::size_t header = 4;
    frame.raw_frame_bytes = static_cast<std::size_t>((bytes[2] << 8) | bytes[3]);
    if (frame.raw_frame_bytes == 0xffff) {
        header = 7;
        if (bytes.size() < header) return incomplete(header);
        frame.raw_frame_bytes = static_cast<std::size_t>((bytes[4] << 16) | (bytes[5] << 8) | bytes[6]);
    }
    frame.byte_count = header + frame.raw_frame_bytes + (frame.crc_present ? 2 : 0);
    if (bytes.size() < frame.byte_count) return incomplete(frame.byte_count);
    // ETSI TS 103 190-1, G.4.2. Include the transmitted CRC in the division.
    if (frame.crc_present && crc16_ansi(bytes.subspan(2, frame.byte_count - 2)) != 0)
        return {Ac4Status::error, 0, 0, "AC-4 CRC mismatch"};
    bits = BitReader(bytes.subspan(header, frame.raw_frame_bytes));
    const auto error = read_toc_prefix(bits, frame);
    if (!error.empty()) return {Ac4Status::error, 0, 0, error};
    return {Ac4Status::frame_ready, frame.byte_count, 0, {}, frame};
}

using namespace std::string_view_literals;

// Part 1 table 16 and Part 2 §6.2.2.2. A fragmented payload is not
// necessarily headed by audio_size and can even be empty (§5.1.3).
std::pair<std::size_t, std::size_t> audio_range(std::span<const std::uint8_t> bytes) {
    BitReader data(bytes);
    std::uint64_t header;
    if (!data.read(16, header)) throw "truncated AC-4 audio size"sv;
    auto size = header >> 1;
    if (header & 1) {
        unsigned high{};
        if (!variable_bits(data, 7, 0, high)) throw "invalid AC-4 audio size extension"sv;
        size += std::uint64_t{high} << 15;
    }
    if (size > data.remaining_bits() / 8) throw "AC-4 audio exceeds substream"sv;
    return {data.position() / 8, static_cast<std::size_t>(size)};
}

// b_audio_ndot can vary between the first fragment and its continuations.
Ac4Audio audio_coding(Ac4Audio a) {
    a.independent_mask = 0;
    // Shared payloads have one syntax but can have distinct speaker
    // assignments per presentation. The decoder checks the selected
    // slots. Core skips the upmix payload after the control header.
    a.ajoc_downmix_assignment = a.ajoc_upmix_assignment = {};
    a.direct_assignment = {};
    a.ajoc_distribute_bed = a.ajoc_oamd_common_present = false;
    a.ajoc_oamd_extension = a.ajoc_empty_oamd_extension = false;
    a.ajoc_oamd_control = {};
    a.ajoc_upmix_static_count = 0;
    return a;
}

// Part 1 §4.2.3 and Part 2 §6.2.1. Presentations can share a group, so the
// group's frame clock is resolved before reading its variable number of flags.
struct GroupFormat {
    unsigned factor{}, fraction{};
    bool associated{}, dialogue{}; // Extended metadata branches for substream version 0.
    bool operator==(const GroupFormat&) const = default;
};

class Directory {
    BitReader bits;
    Ac4Inspection& out;
    const Ac4Frame& frame;
    std::vector<unsigned> presentation_ids;
    // Bound expansion of short descriptors independently of the 24-bit sync frame size.
    std::uint64_t entries_left{65536};

    void account(std::uint64_t count) {
        if (count > entries_left) throw "AC-4 directory exceeds inspection limit"sv;
        entries_left -= count;
    }

    unsigned read(unsigned width = 1) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated AC-4 TOC"sv;
        return static_cast<unsigned>(value);
    }

    void skip_bytes(std::uint64_t count) {
        if (count > bits.remaining_bits() / 8) throw "truncated AC-4 extension"sv;
        (void)bits.skip(static_cast<std::size_t>(count) * 8);
    }

    unsigned variable(unsigned width, unsigned bias = 0) {
        unsigned value;
        if (!variable_bits(bits, width, bias, value)) throw "invalid AC-4 integer extension"sv;
        return value;
    }

    unsigned index(unsigned width = 2) {
        const auto n = read(width);
        return n == (1U << width) - 1 ? variable(2, n) : n;
    }

    unsigned count() {
        const auto n = read(2);
        return n ? n : variable(2, 4);
    }

    unsigned multiple() {
        const auto n = read(2) + 2;
        return n == 5 ? variable(2, n) : n;
    }

    void emdf(Ac4Presentation& p) {
        (void)index(); // emdf_version
        if (read(3) == 7) (void)variable(3, 7);
        if (read()) {
            account(1);
            p.emdf_substreams.push_back(index());
        }
        constexpr unsigned lengths[]{0, 1, 4, 16};
        const auto primary = lengths[read(2)];
        skip_bytes(primary + lengths[read(2)]);
    }

    void content(Ac4Group& group) {
        if (!read()) return;
        group.content_classifier = read(3);
        if (read()) {
            if (read()) (void)read(17); // Serial tag start and chunk.
            else skip_bytes(read(6));
        }
    }

    // Part 1 table 88 and Part 2 table 56 use the same prefix tree up to 7.1.
    unsigned channel_mode(bool grouped) {
        if (!read()) return 0;
        if (!read()) return 1;
        const auto short_code = read(2);
        if (short_code < 3) return 2 + short_code;
        const auto code = read(3);
        if (code < 6) return 5 + code;
        if (!grouped) throw "reserved AC-4 channel mode"sv;
        if (code == 6) return 11 + read();
        const auto extension = read(2);
        if (extension == 3) throw "reserved AC-4 channel mode"sv;
        return 13 + extension;
    }

    // Part 2 tables 57–59 distinguish coded and original channels.
    void channels(Ac4Audio& a, bool grouped) {
        const auto mode = channel_mode(grouped);
        constexpr unsigned widths[]{1, 2, 3, 5, 6, 7, 8, 7, 8, 7, 8, 11, 12, 13, 14, 24};
        a.channel_mode = mode;
        a.channel_count = a.original_channel_count = widths[mode];
        if (mode >= 11 && mode <= 14) {
            if (!read()) a.original_channel_count -= 2;
            if (!read()) --a.original_channel_count;
            a.original_channel_count -= 4 - 2 * static_cast<unsigned>(std::popcount(read(2)));
        }
    }

    unsigned isf() {
        const auto config = read(3);
        if (config >= detail::isf_rings.size()) throw "reserved AC-4 ISF configuration"sv;
        return config;
    }

    // Table 62 expressed in the standard speaker groups of Table 65.
    unsigned bed_code() {
        constexpr unsigned masks[]{0x01, 0x03, 0x0f, 0x4f, 0xaf, 0x1f, 0x5f, 0xbf};
        return masks[read(3)];
    }

    // Part 2 §§6.2.1.10, 6.3.2.10.8. The last array element is
    // the low bit of a packed mask. A-JOC ignores both LFE flags.
    unsigned ajoc_assignment(unsigned signals, Ac4AjocAssignment& assignment) {
        using Kind = Ac4AjocAssignment::Kind;
        Kind kind;
        unsigned assigned{}, value{};
        if (read()) {
            kind = Kind::isf;
            value = isf();
            const auto& rings = detail::isf_rings[value];
            assigned = std::accumulate(rings.begin(), rings.end(), 0u);
        } else if (read()) {
            kind = Kind::standard_bed;
            value = bed_code() & ~(1u << 2); // Table 63 omits the direct bed's LFE.
        } else if (read()) {
            if (read()) {
                kind = Kind::individual_bed;
                value = read(17) & ~((1U << 3) | (1U << 16));
                assigned = static_cast<unsigned>(std::popcount(value));
            } else {
                kind = Kind::standard_bed;
                value = read(10) & ~((1U << 2) | (1U << 9));
            }
        } else {
            const auto minus_one = read(static_cast<unsigned>(std::bit_width(signals - 1)));
            if (minus_one >= signals) throw "invalid AC-4 bed assignment count"sv;
            assigned = minus_one + 1;
            kind = Kind::individual_bed;
            for (unsigned i = 0; i < assigned; ++i) {
                const auto speaker = read(4);
                if (speaker == 3) throw "reserved AC-4 bed assignment"sv;
                // Table 66 requires table order. A mask represents the
                // list exactly only for distinct, increasing indices.
                const auto bit = 1U << speaker;
                if (bit <= value) kind = Kind::none;
                value |= bit;
            }
        }
        // Every selected standard group except C contributes a pair.
        if (kind == Kind::standard_bed)
            assigned = 2 * static_cast<unsigned>(std::popcount(value)) - ((value >> 1) & 1);
        if (assigned > signals) throw "AC-4 static objects exceed A-JOC signals"sv;
        assignment.kind = assigned ? kind : Kind::none;
        assignment.value = static_cast<std::uint16_t>(value);
        return assigned;
    }

    void objects(Ac4Audio& a) {
        a.ajoc = read();
        if (a.ajoc) {
            a.lfe = read();
            unsigned downmix = 5;
            a.ajoc_static_downmix = read();
            if (!a.ajoc_static_downmix) {
                downmix = read(4) + 1;
                a.ajoc_downmix_dynamic_only = read();
                if (!a.ajoc_downmix_dynamic_only)
                    a.ajoc_downmix_static_count =
                        static_cast<std::uint8_t>(ajoc_assignment(downmix, a.ajoc_downmix_assignment));
            }
            a.ajoc_oamd_common_present = read();
            if (a.ajoc_oamd_common_present) { // Bounded OAMD common data (§6.2.8.1).
                if (!read()) (void)read(5);
                a.ajoc_distribute_bed = read();
                a.ajoc_oamd_extension = read();
                if (a.ajoc_oamd_extension) {
                    const auto extension = ac4::read_common_extension(bits);
                    a.ajoc_oamd_control = extension.control;
                    a.ajoc_empty_oamd_extension = extension.control.mode == Ac4OamdControl::none && !extension.headphone;
                }
            }
            auto upmix = read(4) + 1;
            if (upmix == 16) upmix = variable(3, 16);
            if (a.lfe && upmix == std::numeric_limits<unsigned>::max())
                throw "AC-4 object count overflow"sv;
            a.ajoc_dynamic_only = read();
            if (!a.ajoc_dynamic_only)
                a.ajoc_upmix_static_count = ajoc_assignment(upmix, a.ajoc_upmix_assignment);
            a.ajoc_downmix_count = downmix + a.lfe;
            a.object_count = upmix + a.lfe;
            return;
        }

        // Table 60 defines the track count. A bed or ISF assignment can
        // extend across multiple substreams and is not a local track count.
        constexpr unsigned fullband[]{0, 1, 2, 3, 5};
        const auto code = read(3);
        if (code >= std::size(fullband)) throw "reserved AC-4 object count"sv;
        using Kind = Ac4DirectAssignment::Kind;
        a.dynamic_objects = read();
        if (a.dynamic_objects) {
            a.lfe = read();
        } else if (read()) {
            if (!read()) a.direct_assignment = {Kind::bed_continuation};
            else if (read()) a.direct_assignment = {Kind::standard_bed, bed_code()};
            else if (read()) a.direct_assignment = {Kind::individual_bed, read(17)};
            else a.direct_assignment = {Kind::standard_bed, read(10)};
            // §6.3.2.10.4–6: the bed assignment signals the first LFE.
            // The group resolves LFE2 on the following continuation.
            a.lfe = a.direct_assignment.lfe_index().has_value();
        } else if (read()) {
            if (read()) a.direct_assignment = {Kind::isf, isf()};
            else a.direct_assignment = {Kind::isf_continuation};
        } else {
            skip_bytes(read(4));
        }
        a.object_count = fullband[code] + a.lfe;
    }

    void audio(Ac4Group& group, unsigned factor, bool grouped, bool channel, bool present, bool hsf) {
        account(1);
        auto& a = group.audio.emplace_back();
        if (grouped) a.substream_version = channel && frame.bitstream_version == 1 ? read() : 1;
        if (channel) channels(a, grouped);
        else objects(a);
        a.sample_rate = frame.sample_rate;
        if (frame.sample_rate == 48000 && read()) a.sample_rate *= read() ? 4 : 2;
        if (read() && (read(3) & 1)) (void)read(2); // Part 1 table 90.
        if (a.channel_mode && *a.channel_mode >= 7 && *a.channel_mode <= 10) (void)read();
        if (!grouped) content(group);
        for (unsigned i = 0; i < factor; ++i) a.independent_mask |= read() << i;
        if (present) {
            a.substream_index = index();
            if (hsf) a.hsf_substream = index();
        }
    }

    void group(unsigned factor) {
        auto& g = out.groups.emplace_back();
        const bool present = read();
        const bool hsf = read();
        const auto n = read() ? 1 : multiple();
        const bool channel = read();
        if (!channel && read()) {
            g.oamd_independent = read();
            if (present) g.oamd_substream = index();
        }
        for (unsigned i = 0; i < n; ++i) {
            audio(g, factor, true, channel, present, hsf);
            auto& lane = g.audio.back();
            using Kind = Ac4DirectAssignment::Kind;
            if (!i || lane.direct_assignment.kind != Kind::bed_continuation) continue;
            // §6.3.2.10.6, Tables 64–65. A dual-LFE mask supplies the
            // second substream's mono_data(1) even though it has no mask.
            const auto& first = g.audio[i - 1];
            const auto& bed = first.direct_assignment;
            const auto second = bed.kind == Kind::standard_bed ? 0x200u : 0x10000u;
            if (first.lfe && (bed.value & second)) {
                lane.lfe = true;
                ++lane.object_count;
            }
        }
        content(g);
    }

    void clock(Ac4Presentation& p, bool grouped) {
        const auto f = frame.frame_rate_index;
        p.rate_factor = 1;
        if ((f <= 4 || (f >= 7 && f <= 9)) && read())
            p.rate_factor = (f >= 2 && f <= 4 && read()) ? 4 : 2;
        if (grouped && f >= 5 && f <= 12 && p.rate_factor == 1 && read())
            p.rate_fraction = (f >= 10 && read()) ? 4 : 2;
    }

    void configuration(Ac4Presentation& p) {
        p.config.reset();
        if (!read()) p.config = index(3);
    }

    void components(Ac4Presentation& p, bool grouped) {
        bool hsf{};
        unsigned n = 1;
        if (p.config) {
            if (grouped) p.multi_pid = read();
            else hsf = read();
            if (*p.config <= 4) n = *p.config < 3 ? 2 : 3;
            else if (*p.config == 5 && grouped) n = multiple();
            else if (*p.config > 5) throw "unsupported AC-4 presentation configuration"sv;
        }
        account(n);
        for (unsigned i = 0; i < n; ++i) {
            if (frame.bitstream_version == 2) {
                p.groups.push_back(index(3));
            } else {
                p.groups.push_back(static_cast<unsigned>(out.groups.size()));
                if (grouped) group(p.rate_factor);
                else audio(out.groups.emplace_back(), p.rate_factor, false, true, true, hsf && i == 0);
            }
        }
    }

    void additional_emdf(Ac4Presentation& p) {
        const auto n = count();
        for (unsigned i = 0; i < n; ++i) emdf(p);
    }

    void presentation_body(Ac4Presentation& p, bool grouped) {
        if (p.config == 6) {
            additional_emdf(p);
            return;
        }
        const bool embedded = grouped && frame.bitstream_version == 1;
        if (!embedded) p.md_compat = read(3);
        if (read()) {
            p.id = variable(2);
            // Part 1 IDs indicate membership. Only Part 2 §6.3.2.2.4a
            // assigns a unique identifier in ac4_presentation_v1_info.
            if (grouped) presentation_ids.push_back(*p.id);
        }
        clock(p, grouped);
        if (frame.iframe_global && frame.sequence_counter % p.rate_fraction)
            throw "AC-4 continuation declares a global I-frame"sv;
        emdf(p);
        if (grouped && read()) p.enabled = read();

        if (!grouped && p.version == 1) {
            // A version-1 wrapper counts the nested presentation in bytes
            // relative to this bit position, not to the start of the TOC.
            (void)read(); // b_hsf_ext of the wrapper
            std::uint64_t length = read(5);
            if (read()) length += std::uint64_t{variable(2)} << 5;
            auto nested = bits;
            skip_bytes(length);
            std::swap(nested, bits);
            (void)bits.limit(static_cast<std::size_t>(length) * 8);
            // §6.2.1.3 inherits md_compat from the wrapper, but has its
            // own optional ID, independent of the outer membership.
            p.id.reset();
            configuration(p);
            presentation_body(p, true);
            bits = nested;
        } else {
            components(p, grouped);
        }
        p.pre_virtualized |= read() != 0;
        const bool additional = read();
        if (grouped) {
            p.alternative = read();
            p.independent = read();
            p.presentation_substream = index();
        }
        if (additional) additional_emdf(p);
    }

    void presentations() {
        const bool grouped = frame.bitstream_version == 2;
        if (grouped && read()) {
            out.program_id = static_cast<std::uint16_t>(read(16));
            if (read()) skip_bytes(16); // program_uuid
        }
        account(frame.presentations);
        for (unsigned i = 0; i < frame.presentations; ++i) {
            auto& p = out.programs.emplace_back();
            configuration(p);
            while (read())
                if (++p.version > 2) throw "unsupported AC-4 presentation version"sv;
            // Part 2 table 4: only version 1 can contain a wrapped presentation.
            const bool wrapper = frame.bitstream_version == 1 && p.config == 7;
            if (grouped ? p.version == 0 : p.version != static_cast<unsigned>(wrapper))
                throw "invalid AC-4 presentation version"sv;
            presentation_body(p, grouped);
        }
        std::sort(presentation_ids.begin(), presentation_ids.end());
        if (std::adjacent_find(presentation_ids.begin(), presentation_ids.end()) != presentation_ids.end())
            throw "duplicate AC-4 presentation ID"sv;
    }

    std::vector<GroupFormat> resolve_groups() {
        std::vector<GroupFormat> formats;
        for (const auto& p : out.programs) {
            for (std::size_t role = 0; role < p.groups.size(); ++role) {
                const auto i = p.groups[role];
                if (i >= formats.size()) {
                    const auto start = static_cast<unsigned>(formats.size());
                    if (frame.bitstream_version == 2) account(std::uint64_t{i} - start + 1);
                    formats.resize(std::size_t{i} + 1);
                }
                GroupFormat format{p.rate_factor, p.rate_fraction};
                if (frame.bitstream_version < 2) {
                    // Part 1 tables 85 and 158a, §4.3.12.4. Inline groups
                    // can signal the same metadata by role or classifier.
                    const auto type = out.groups[i].content_classifier;
                    format.associated = type == 2 || type == 3 || type == 5 ||
                        (p.config >= 2 && p.config <= 4 && role + 1 == p.groups.size());
                    format.dialogue = type == 4 || (role == 1 && (p.config == 0 || p.config == 3));
                }
                if (formats[i].factor && formats[i] != format) throw "conflicting AC-4 group clocks"sv;
                formats[i] = format;
            }
        }
        if (frame.bitstream_version == 2) {
            for (const auto format : formats) {
                if (!format.factor) throw "unsupported unreferenced AC-4 substream group"sv;
                group(format.factor);
            }
        }
        return formats;
    }

    void table() {
        const auto n = count();
        const bool explicit_size = n > 1 || read();
        account(n);
        for (unsigned i = 0; i < n; ++i) {
            auto& s = out.substreams.emplace_back();
            s.size_present = explicit_size;
            if (explicit_size) {
                const bool more = read();
                std::uint64_t size = read(10);
                if (more) size += std::uint64_t{variable(2)} << 10;
                if (size > frame.raw_frame_bytes) throw "invalid AC-4 substream size"sv;
                s.byte_count = static_cast<std::size_t>(size);
            }
        }
        (void)bits.align_to_byte();
        out.toc_bytes = bits.position() / 8;
        if (frame.payload_base > bits.remaining_bits() / 8) throw "AC-4 payload base exceeds frame"sv;
        auto remaining = bits.remaining_bits() / 8 - frame.payload_base;
        const auto raw_end = frame.byte_count - (frame.crc_present ? 2 : 0);
        for (auto& s : out.substreams) {
            s.byte_offset = raw_end - remaining;
            if (!explicit_size) s.byte_count = remaining;
            if (s.byte_count > remaining) throw "AC-4 substream exceeds frame"sv;
            remaining -= s.byte_count;
        }
    }

    void references(std::span<const std::uint8_t> input, const std::vector<GroupFormat>& formats) {
        // Part 1 table 16 and Part 2 §6.2.2. A physical entry can be
        // shared across presentations and groups. Compare its payload
        // syntax independently of labels and auxiliary references.
        enum class Kind { unused, audio, hsf, presentation, emdf, oamd };
        struct Reference {
            Kind kind{};
            GroupFormat format{};
            bool independent{}, alternative{};
            const Ac4Audio* audio{};
            bool shared_roles{};
        };
        const auto syntax = [](const Ac4Audio& a) {
            return std::tie(a.sample_rate, a.substream_version, a.channel_mode, a.object_count, a.lfe,
                            a.ajoc, a.ajoc_downmix_count, a.ajoc_static_downmix,
                            a.ajoc_dynamic_only, a.ajoc_downmix_dynamic_only, a.ajoc_downmix_static_count);
        };
        bool shared_roles{}, shared_oamd{};
        std::vector<Reference> refs(out.substreams.size());
        const auto bind = [&](std::optional<unsigned> i, Reference ref) {
            if (!i) return;
            if (*i >= refs.size()) throw "invalid AC-4 substream index"sv;
            auto& current = refs[*i];
            if (current.kind != Kind::unused) {
                if (current.kind != ref.kind || current.format != ref.format ||
                    current.independent != ref.independent || current.alternative != ref.alternative ||
                    (ref.audio && syntax(*current.audio) != syntax(*ref.audio)))
                    throw "conflicting AC-4 substream references"sv;
                if (ref.kind == Kind::oamd) shared_oamd = true;
                if (ref.audio && ref.audio->dynamic_objects != current.audio->dynamic_objects)
                    shared_roles = current.shared_roles = true;
                return;
            }
            current = ref;
            if (ref.audio && ref.format.fraction == 1) {
                auto& s = out.substreams[*i];
                const auto [offset, size] = audio_range(input.subspan(s.byte_offset, s.byte_count));
                s.audio_offset = s.byte_offset + offset;
                s.audio_bytes = size;
            }
        };
        for (const auto& p : out.programs) {
            // §5.1.3 keeps the presentation intact in the first transmission.
            bind(p.presentation_substream, {Kind::presentation, {}, p.independent, p.alternative});
            for (const auto i : p.emdf_substreams) bind(i, {Kind::emdf});
        }
        for (unsigned i = 0; i < out.groups.size(); ++i) {
            const auto& g = out.groups[i];
            const auto format = formats[i];
            bind(g.oamd_substream, {Kind::oamd, {.fraction = format.fraction}, g.oamd_independent});
            for (unsigned k = 0; k < g.audio.size(); ++k) {
                const auto& a = g.audio[k];
                bind(a.hsf_substream, {Kind::hsf});
                if (!a.substream_index) continue;
                // Part 2 §6.2.7.4 carries b_dialog in version 1 itself.
                const auto coding = a.substream_version ? GroupFormat{format.factor, format.fraction} : format;
                for (unsigned j = 0; j < format.factor; ++j) {
                    const bool independent = (a.independent_mask >> j) & 1U;
                    bind(*a.substream_index + j, {Kind::audio, coding, independent, false, &a});
                }
                // Part 2 §6.2.1.4: a fraction > 1 implies factor = 1.
                if (format.fraction > 1) {
                    auto& source = out.substreams[*a.substream_index].fragment_source;
                    // Stabilize the representative when the same audio is referenced
                    // under both roles and the group order changes between fragments.
                    if (!source || (refs[*a.substream_index].shared_roles && a.dynamic_objects))
                        source = Ac4Substream::Source{format.fraction, i, k, coding.associated, coding.dialogue};
                }
            }
        }
        if (!shared_roles && !shared_oamd) return;

        // §6.2.2.4 carries oamd_dyndata_multi only for non-alternative
        // presentations. A group can be referenced by both kinds.
        struct Usage { bool alternative{}, group_oamd{}; };
        std::vector<Usage> usage(out.groups.size());
        for (const auto& p : out.programs) {
            for (auto g : p.groups) {
                if (p.alternative) usage[g].alternative = true;
                else usage[g].group_oamd = true;
            }
        }

        // A shared oamd_dyndata_multi follows object order (§6.2.8.4),
        // independently of audio substream boundaries and speaker labels.
        const auto dynamic_mask = [](const Ac4Group& group) {
            std::vector<bool> mask;
            for (const auto& a : group.audio) {
                if (a.ajoc) continue;
                if (a.lfe) mask.push_back(false);
                mask.insert(mask.end(), a.object_count - a.lfe, a.dynamic_objects);
            }
            return mask;
        };
        std::vector<const Ac4Group*> owners(refs.size());
        for (unsigned i = 0; i < out.groups.size(); ++i) {
            const auto& group = out.groups[i];
            // §6.2.7.1. A physical audio payload shared across roles
            // requires separate group metadata rather than inline data.
            for (const auto& a : group.audio) {
                if (!a.substream_index) continue;
                for (unsigned j = 0; j < formats[i].factor; ++j) {
                    if (!refs[*a.substream_index + j].shared_roles) continue;
                    if (usage[i].alternative || !group.oamd_substream ||
                        (!a.dynamic_objects && a.direct_assignment.kind == Ac4DirectAssignment::Kind::none))
                        throw "conflicting AC-4 substream references"sv;
                }
            }
            // Distinct audio slots can still address a single OAMD payload.
            if (!usage[i].group_oamd || !group.oamd_substream) continue;
            auto& owner = owners[*group.oamd_substream];
            if (owner && dynamic_mask(*owner) != dynamic_mask(group))
                throw "conflicting AC-4 OAMD object types"sv;
            owner = &group;
        }
    }

public:
    Directory(BitReader prefix, Ac4Inspection& result) : bits(prefix), out(result), frame(result.frame) {}

    void parse(std::span<const std::uint8_t> input) {
        presentations();
        const auto formats = resolve_groups();
        table();
        references(input, formats);
    }
};
} // namespace

Ac4Result probe_ac4_frame(std::span<const std::uint8_t> bytes, bool at_end) noexcept {
    BitReader bits({});
    return read_frame(bytes, at_end, bits);
}

Ac4Inspection inspect_ac4_frame(std::span<const std::uint8_t> bytes, bool at_end) try {
    BitReader bits({});
    Ac4Inspection result;
    static_cast<Ac4Result&>(result) = read_frame(bytes, at_end, bits);
    if (result.status == Ac4Status::frame_ready) Directory(bits, result).parse(bytes);
    return result;
} catch (std::string_view error) {
    return {{Ac4Status::error, 0, 0, error}};
}

Ac4Inspection inspect_ac4_sample(std::span<const std::uint8_t> bytes) try {
    BitReader bits(bytes);
    Ac4Inspection result;
    result.frame.raw_frame_bytes = result.frame.byte_count = bytes.size();
    if (const auto error = read_toc_prefix(bits, result.frame); !error.empty())
        return {{Ac4Status::error, 0, 0, error}};
    Directory(bits, result).parse(bytes);
    result.consumed_bytes = bytes.size();
    result.status = Ac4Status::frame_ready;
    return result;
} catch (std::string_view error) {
    return {{Ac4Status::error, 0, 0, error}};
}

Ac4Assembly Ac4Assembler::push(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                               std::uint64_t frame_offset) {
    return push(info, bytes, frame_offset, std::nullopt);
}

Ac4Assembly Ac4Assembler::push(const Ac4Inspection& info, std::span<const std::uint8_t> bytes,
                               std::uint64_t frame_offset, std::optional<unsigned> substream) try {
    const auto& frame = info.frame;
    if (info.status != Ac4Status::frame_ready || bytes.size() < frame.byte_count)
        throw "incomplete AC-4 frame for assembly"sv;
    if (substream && (*substream >= info.substreams.size() || !info.substreams[*substream].fragment_source))
        throw "expected a fragmented AC-4 audio substream"sv;
    const auto sequence = frame.sequence_counter;
    if (!pending_.empty()) {
        // A splice (0) starts a new unit. Its successor may have any nonzero
        // sequence counter, but the phase must still match each partial unit.
        if (!sequence || (sequence_ && sequence != sequence_ % 1020 + 1))
            throw "discontinuous AC-4 fragment sequence"sv;
        if (version_ != frame.bitstream_version || rate_index_ != frame.frame_rate_index ||
            substreams_ != info.substreams.size())
            throw "AC-4 frame configuration changed during assembly"sv;
    }

    // §5.1.3. Both lists are in physical substream order. Walk each table
    // entry once regardless of the number of presentations sharing it.
    Ac4Assembly result;
    std::vector<Partial> next;
    auto previous = pending_.begin();
    const auto end = substream ? *substream + 1 : info.substreams.size();
    for (unsigned i = substream.value_or(0); i < end; ++i) {
        const auto& s = info.substreams[i];
        if (!s.fragment_source) continue;
        const auto [fraction, group, audio, associated, dialogue] = *s.fragment_source;
        const auto coding = audio_coding(info.groups[group].audio[audio]);
        const auto phase = sequence % fraction;
        Partial part;
        if (phase == 0) {
            part.packet.substream_index = i;
            part.packet.rate_fraction = fraction;
            part.coding = coding;
            part.associated = associated;
            part.dialogue = dialogue;
        } else {
            if (previous == pending_.end() || previous->packet.substream_index != i ||
                previous->packet.rate_fraction != fraction || previous->packet.fragments.size() != phase)
                throw "missing or misaligned AC-4 audio fragment"sv;
            if (previous->coding != coding || previous->associated != associated || previous->dialogue != dialogue)
                throw "AC-4 audio coding changed during assembly"sv;
            part = std::move(*previous++);
        }

        auto& packet = part.packet;
        const auto fragment = bytes.subspan(s.byte_offset, s.byte_count);
        packet.fragments.push_back({sequence, frame_offset, s.byte_offset, s.byte_count});
        packet.bytes.insert(packet.bytes.end(), fragment.begin(), fragment.end());
        if (phase + 1 == fraction) {
            const auto [offset, size] = audio_range(packet.bytes);
            packet.audio_offset = offset;
            packet.audio_bytes = size;
            result.completed.push_back(std::move(packet));
        } else {
            next.push_back(std::move(part));
        }
    }
    if (previous != pending_.end()) throw "missing AC-4 audio fragment"sv;
    pending_ = std::move(next);
    sequence_ = sequence;
    version_ = frame.bitstream_version;
    rate_index_ = frame.frame_rate_index;
    substreams_ = info.substreams.size();
    return result;
} catch (std::string_view error) {
    reset();
    return {error};
} catch (...) {
    reset();
    throw;
}

std::string_view Ac4Assembler::finish() noexcept {
    const bool complete = pending_.empty();
    reset();
    return complete ? std::string_view{} : "truncated AC-4 audio fragment sequence"sv;
}

void Ac4Assembler::reset() noexcept {
    pending_.clear();
}

} // namespace ooa
