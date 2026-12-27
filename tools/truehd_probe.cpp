// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_probe.hpp>
#include "truehd_slots.hpp"
#include "../src/cli/truehd_input.hpp"
#include "../src/truehd_oamd.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iostream>
#include <limits>
#include <optional>
#include <string_view>
#include <utility>

namespace {
using namespace ooa;

void report(const TruehdResult& result, const TruehdPresentations& map, unsigned dynamic) {
    const auto& unit = result.unit;
    std::cout << R"({"type":")" << (unit.major ? "major" : "minor")
              << R"(","offset":)" << result.byte_offset
              << R"(,"bytes":)" << unit.byte_count
              << R"(,"input_timing":)" << unit.input_timing
              << R"(,"output_sample":)" << unit.output_sample
              << R"(,"segment_bytes":[)";
    for (unsigned i = 0; i < map.substreams; ++i)
        std::cout << (i ? "," : "") << unit.segments[i].size();
    std::cout << R"(],"extra_bytes":)" << unit.extra_data.size();
    if (unit.major) {
        std::cout << R"(,"sample_rate":)" << map.sample_rate << R"(,"presentation_masks":[)";
        for (unsigned i = 0; i < map.masks.size(); ++i)
            std::cout << (i ? "," : "") << map.masks[i];
        std::cout << R"(],"dynamic_count":)" << dynamic << R"(,"fourth_slots":[)";
        for (unsigned i = 0; i < map.fourth.size(); ++i) {
            std::cout << (i ? ",\"" : "\"");
            write_truehd_slot(map.fourth[i]);
            std::cout << '"';
        }
        std::cout << ']';
    }
    std::cout << "}\n";
}

int fail(std::string_view reason, std::uint64_t offset) {
    std::cerr << "TrueHD AU at byte " << offset << ": " << reason << '\n';
    return 1;
}

bool read_oamd(const char* path, OamdFrame& frame) {
    // One standalone OAMD v0 payload, bounded separately from the input stream.
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    const std::streamoff size = input.tellg();
    if (size <= 0 || size > 1024 * 1024) return false;
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!input.seekg(0).read(reinterpret_cast<char*>(bytes.data()), size)) return false;
    auto parsed = OamdDecoder{}.decode({bytes, 0, bytes.size() * 8});
    if (parsed.error != OamdError::none || parsed.frame.program.slots.empty()) return false;
    for (const auto& diagnostic : parsed.frame.issues) {
        if (diagnostic.issue == OamdIssue::unverified_nonstandard_order ||
            diagnostic.issue == OamdIssue::reserved_program_category) return false;
    }
    frame = std::move(parsed.frame);
    return true;
}

std::optional<std::uint64_t> number(std::string_view arg) {
    std::uint64_t value;
    const auto end = arg.data() + arg.size();
    const auto [ptr, error] = std::from_chars(arg.data(), end, value);
    if (error != std::errc{} || ptr != end) return std::nullopt;
    return value;
}

struct Anchor {
    std::uint64_t au, sample, offset, offset_pcm;
};

std::string_view report_updates(const OamdObjects& objects, Anchor anchor, const TruehdPresentations& map,
                                std::optional<std::uint64_t> units, std::uint64_t& last_target) {
    // An external anchor is checked after EOF. In-band updates stream in AU
    // order; retain only the latest target for the same range check at EOF.
    const detail::TruehdOamdClock timing{map.sample_rate};
    const auto available = std::numeric_limits<std::uint64_t>::max() - anchor.sample;
    if (anchor.offset_pcm > available) return "oamd_time_overflow";
    for (const auto& update : objects.updates) {
        const auto start = timing.pcm_samples(update.start_sample);
        if (start + timing.pcm_samples(update.ramp_samples) > available - anchor.offset_pcm)
            return "oamd_time_overflow";
        if (units && (anchor.offset_pcm + start) / map.samples_per_unit >= *units - anchor.au)
            return "oamd_update_out_of_range";
    }
    for (unsigned i = 0; i < objects.updates.size(); ++i) {
        const auto& update = objects.updates[i];
        const auto delay = anchor.offset_pcm + timing.pcm_samples(update.start_sample);
        const auto ramp = timing.pcm_samples(update.ramp_samples);
        const auto begin = anchor.sample + delay;
        const auto target = anchor.au + delay / map.samples_per_unit;
        last_target = std::max(last_target, target);
        std::cout << R"({"type":")" << (units ? "external_oamd_update" : "embedded_oamd_update")
                  << R"(","anchor_au":)" << anchor.au
                  << R"(,"anchor_sample":)" << anchor.sample
                  << R"(,"sample_offset":)" << anchor.offset
                  << R"(,"oamd_sample_offset":)" << objects.sample_offset
                  << R"(,"block_offset_factor":)" << update.block_offset_factor
                  << R"(,"update_index":)" << i
                  << R"(,"begin_sample":)" << begin
                  << R"(,"end_sample":)" << begin + ramp
                  << R"(,"ramp_samples":)" << ramp
                  << R"(,"target_au":)" << target;
        if (map.sample_rate == 96000) {
            std::cout << R"(,"sample_rate":)" << map.sample_rate << R"(,"oamd_rate":48000)"
                      << R"(,"sample_offset_pcm":)" << anchor.offset_pcm
                      << R"(,"oamd_ramp_samples":)" << update.ramp_samples;
        }
        std::cout << R"(,"active_columns":[)";
        bool first = true;
        for (unsigned column = 0; column < update.objects.size(); ++column) {
            if (!update.objects[column].active) continue;
            std::cout << (first ? "" : ",") << column;
            first = false;
        }
        std::cout << "]}\n";
    }
    return {};
}

void report_metadata(const TruehdOamd& data, std::uint64_t au, std::uint64_t sample,
                     unsigned sample_rate, TruehdEvolutionClock mode,
                     const std::optional<detail::TruehdOamdClock::Evolution>& outer) {
    std::cout << R"({"type":"embedded_oamd","au":)" << au
              << R"(,"output_sample":)" << sample
              << R"(,"payload_bytes":)" << data.frame.payload.size()
              << R"(,"slot_count":)" << data.frame.program.slots.size()
              << R"(,"key_id":)" << data.key_id
              << R"(,"protection_codes":[)" << unsigned(data.primary_code) << ',' << unsigned(data.secondary_code)
              << R"(],"protection_verified":false)";
    // Preserve the coded Evolution fields separately from the PCM timeline.
    const auto& c = data.config;
    const auto optional = [](const auto& value) {
        if (value) std::cout << +*value;
        else std::cout << "null";
    };
    std::cout << R"(,"sample_offset":)";
    optional(c.sample_offset);
    std::cout << R"(,"duration":)";
    optional(c.duration);
    if (sample_rate == 96000) {
        const char* clock = "unambiguous";
        if (!outer) clock = "unresolved";
        else if (mode == TruehdEvolutionClock::pcm) clock = "pcm";
        else if (mode == TruehdEvolutionClock::metadata_48k) clock = "metadata-48k";
        std::cout << R"(,"evolution_clock":")" << clock << R"(","sample_offset_pcm":)";
        if (outer && c.sample_offset) std::cout << outer->offset;
        else std::cout << "null";
        std::cout << R"(,"duration_pcm":)";
        if (outer && c.duration) std::cout << outer->duration;
        else std::cout << "null";
    }
    // Explicit offset plus explicit duration: the first sample after the
    // period the payload declares. Either one absent leaves it unknown.
    std::cout << R"(,"coverage_end_sample":)";
    if (outer && c.sample_offset && c.duration) std::cout << sample + outer->offset + outer->duration;
    else std::cout << "null";
    std::cout << R"(,"group_id":)";
    optional(c.group_id);
    std::cout << R"(,"codec_data":)";
    optional(c.codec_data);
    std::cout << R"(,"discard_unknown":)" << (c.discard_unknown ? "true" : "false")
              << R"(,"frame_aligned":)";
    if (c.frame_aligned) std::cout << (*c.frame_aligned ? "true" : "false");
    else std::cout << "null";
    const auto duplicate = [&](bool flag) {
        if (c.frame_aligned != true) return "null";
        return flag ? "true" : "false";
    };
    std::cout << R"(,"create_duplicate":)" << duplicate(c.create_duplicate)
              << R"(,"remove_duplicate":)" << duplicate(c.remove_duplicate)
              << R"(,"priority":)";
    optional(c.priority);
    std::cout << R"(,"proc_allowed":)";
    optional(c.proc_allowed);
    std::cout << "}\n";
}

constexpr auto usage =
    "ooa probe [--units] [--require-fourth | --require-dynamic]\n"
    "          [--embedded-oamd [--evolution-clock pcm|metadata-48k] |\n"
    "           --oamd payload.bin [--anchor-au N --sample-offset S]] input.thd\n"
    "Inspect TrueHD FBA file headers as JSON Lines. No PCM decoding.\n"
    "MKV/MP4: --stream N selects a zero-based stream. MKV: --segment N selects a clock segment.\n"
    "--units includes minor syncs. --oamd compares declared slots against one raw OAMD payload.\n"
    "--embedded-oamd requires a matching in-band Evolution v0 payload and reports its configuration.\n"
    "At 96 kHz, specify a known Evolution clock for nonzero offsets or explicit durations.\n"
    "Otherwise such payloads are reported without mapping their updates. OAMD uses 48 kHz ticks.\n"
    "At 48 or 96 kHz, time external updates relative to AU N (zero-based, including minor syncs)\n"
    "plus S nonnegative source PCM samples. Update start, end and ramp length use source PCM.\n";
} // namespace

int ooa_truehd_probe_main(int argc, char** argv) try {
    TruehdRange selection;
    bool all_units = false, require_fourth = false, require_dynamic = false, embedded = false;
    auto clock = TruehdEvolutionClock::unambiguous;
    const char* path = nullptr;
    const char* oamd = nullptr;
    std::optional<std::uint64_t> anchor_au, sample_offset;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg(argv[i]);
        if (arg == "--help") {
            std::cout << usage;
            return 0;
        }
        if ((arg == "--stream" || arg == "--segment") && i + 1 < argc) {
            if (!selection.parse(arg, argv[++i])) {
                std::cerr << usage;
                return 2;
            }
        } else if (arg == "--units") all_units = true;
        else if (arg == "--embedded-oamd") embedded = true;
        else if (arg == "--evolution-clock" && clock == TruehdEvolutionClock::unambiguous && i + 1 < argc) {
            const std::string_view value(argv[++i]);
            if (value == "pcm") clock = TruehdEvolutionClock::pcm;
            else if (value == "metadata-48k") clock = TruehdEvolutionClock::metadata_48k;
            else {
                std::cerr << usage;
                return 2;
            }
        } else if (arg == "--require-fourth") require_fourth = true;
        else if (arg == "--require-dynamic") require_dynamic = true;
        else if (arg == "--oamd" && !oamd && i + 1 < argc) oamd = argv[++i];
        else if ((arg == "--anchor-au" || arg == "--sample-offset") && i + 1 < argc) {
            auto& option = arg == "--anchor-au" ? anchor_au : sample_offset;
            const auto value = number(argv[++i]);
            if (option || !value) {
                std::cerr << "Expected one nonnegative integer for " << arg << '\n';
                return 2;
            }
            option = value;
        } else if (!path && !arg.starts_with('-')) path = argv[i];
        else {
            std::cerr << usage;
            return 2;
        }
    }
    if (!path || (oamd && embedded) || anchor_au.has_value() != sample_offset.has_value() ||
        (anchor_au && !oamd) || (!embedded && clock != TruehdEvolutionClock::unambiguous)) {
        std::cerr << usage;
        return 2;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        std::cerr << "Cannot open FBA file\n";
        return 2;
    }
    OamdFrame reference;
    if (oamd && !read_oamd(oamd, reference)) {
        std::cerr << "Expected a raw OAMD v0 payload with verifiable slot order (1 byte to 1 MiB)\n";
        return 2;
    }
    const auto* objects = anchor_au ? detail::truehd_objects(reference).objects : nullptr;
    if (anchor_au && !objects) {
        std::cerr << "Expected one default OAMD object element for external timing\n";
        return 2;
    }

    TruehdProbe probe;
    OamdDecoder embedded_decoder;
    std::vector<OamdSlot> embedded_slots;
    std::uint64_t payloads{}, unresolved{}, last_target{};
    std::uint64_t units{}, majors{}, last_major{};
    std::optional<Anchor> anchor;
    selection.frames = 0; // Report coded AUs without walking empty edits.
    TruehdInput source(input, path, selection);
    // The probe reports each coded AU once, even where MP4 edits replay it.
    source.skip_replays();
    const auto stream = source.stream_index();
    auto bytes = source.next();
    const auto prefix = source.timestamp().size();
    if (prefix) {
        constexpr auto digits = "0123456789abcdef";
        std::cout << R"({"type":"timestamp","raw":")";
        for (auto byte : source.timestamp()) std::cout << digits[byte >> 4] << digits[byte & 15];
        std::cout << "\"}\n";
    }
    for (; !bytes.empty(); bytes = source.next()) {
        while (!bytes.empty()) {
            auto result = probe.push(bytes);
            result.byte_offset += prefix + source.companion_bytes();
            if (result.status == TruehdStatus::error) return fail(result.error, result.byte_offset);
            bytes = bytes.subspan(result.consumed_bytes);
            if (result.status == TruehdStatus::need_input) break;
            if (anchor_au == units)
                anchor = Anchor{units, result.unit.output_sample, *sample_offset, *sample_offset};
            ++units;
            const auto& map = probe.presentations();
            // Retire the container runs for this nominal AU. Header inspection
            // has no decoded tail and reports the original coded clock.
            // A leading empty edit adds output silence, not coded samples.
            if (stream) source.select(map.samples_per_unit, [](unsigned, unsigned) { return true; },
                                      [](unsigned) { return true; });
            if (result.unit.major) {
                if (majors && units != 2 && units - last_major < 8)
                    return fail("short_major_interval", result.byte_offset);
                last_major = units;
                ++majors;
                const auto dynamic = std::count_if(map.fourth.begin(), map.fourth.end(),
                    [](const auto& slot) { return std::holds_alternative<OamdDynamicSlot>(slot); });
                if ((oamd || embedded || require_fourth || require_dynamic) && !map.masks[3])
                    return fail("missing_fourth_presentation", result.byte_offset);
                if (require_dynamic && !dynamic) return fail("no_dynamic_objects", result.byte_offset);
                if (oamd && reference.program.slots != map.fourth)
                    return fail("oamd_slot_mismatch", result.byte_offset);
                if ((objects || embedded) && map.sample_rate != 48000 && map.sample_rate != 96000)
                    return fail("unsupported_oamd_rate", result.byte_offset);
                if (embedded) {
                    if (embedded_slots.empty()) embedded_slots = map.fourth;
                    else if (embedded_slots != map.fourth) return fail("layout_changed", result.byte_offset);
                }
                report(result, map, static_cast<unsigned>(dynamic));
            } else if (units - last_major >= 128) {
                return fail("missing_major_sync", result.byte_offset);
            } else if (all_units) {
                report(result, map, 0);
            }
            if (embedded) {
                const auto parsed = read_truehd_metadata(map, result.unit, embedded_decoder);
                if (!parsed.error.empty()) return fail(parsed.error, result.byte_offset);
                if (!parsed.oamd) continue;
                const auto& data = *parsed.oamd;
                ++payloads;
                const auto outer = detail::TruehdOamdClock{map.sample_rate}.evolution(data.config, clock);
                report_metadata(data, units - 1, result.unit.output_sample, map.sample_rate, clock, outer);
                if (!outer) ++unresolved;
                if (!outer || !data.config.sample_offset) continue;
                const auto* element = detail::truehd_objects(data.frame).objects;
                if (!element) continue;
                const Anchor at{units - 1, result.unit.output_sample, *data.config.sample_offset, outer->offset};
                const auto error = report_updates(*element, at, map, std::nullopt, last_target);
                if (!error.empty()) return fail(error, result.byte_offset);
            }
        }
    }
    const auto end = probe.finish();
    const auto file_end = prefix + source.companion_bytes() + end.byte_offset;
    if (end.status == TruehdStatus::error) return fail(end.error, file_end);
    const auto& map = probe.presentations();
    if (embedded && !payloads) return fail("missing_embedded_oamd", file_end);
    if (embedded && last_target >= units) return fail("oamd_update_out_of_range", file_end);
    if (objects) {
        if (!anchor) return fail("missing_anchor_au", file_end);
        const auto error = report_updates(*objects, *anchor, map, units, last_target);
        if (!error.empty()) return fail(error, file_end);
    }
    std::cout << R"({"type":"summary","scope":"headers","sample_rate":)" << map.sample_rate
              << R"(,"bytes":)" << file_end
              << R"(,"access_units":)" << units << R"(,"major_syncs":)" << majors
              << R"(,"nominal_samples":)" << units * map.samples_per_unit;
    if (source.companion_frames())
        std::cout << R"(,"companion_frames":)" << source.companion_frames()
                  << R"(,"elementary_bytes":)" << end.byte_offset;
    if (stream) std::cout << R"(,"stream":)" << *stream << R"(,"byte_coordinates":"elementary")";
    if (selection.segment) {
        const auto& container = source.container();
        const auto [num, den] = container.time_base();
        std::cout << R"(,"segment":)" << *selection.segment
                  << R"(,"segment_pts":)" << container.segment_pts().value()
                  << R"(,"time_base":[)" << num << ',' << den << ']';
    }
    if (embedded) {
        std::cout << R"(,"embedded_oamd_payloads":)" << payloads;
        if (map.sample_rate == 96000) std::cout << R"(,"unresolved_evolution_payloads":)" << unresolved;
    }
    std::cout << R"(,"oamd_slots_checked":)" << (oamd || embedded ? "true" : "false") << "}\n";
    return std::cout.flush() ? 0 : 2;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
