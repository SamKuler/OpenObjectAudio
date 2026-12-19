// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_probe.hpp>
#include "truehd_slots.hpp"
#include "../src/cli/truehd_input.hpp"
#include "../src/truehd_oamd.hpp"

#include <algorithm>
#include <array>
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
    std::uint64_t au, sample, offset;
};

std::string_view report_updates(const OamdObjects& objects, Anchor anchor, unsigned samples_per_unit,
                                std::optional<std::uint64_t> units, std::uint64_t& last_target) {
    // An external anchor is checked after EOF. In-band updates stream in AU
    // order; retain only the latest target for the same range check at EOF.
    const auto available = std::numeric_limits<std::uint64_t>::max() - anchor.sample;
    if (anchor.offset > available) return "oamd_time_overflow";
    for (const auto& update : objects.updates) {
        if (update.start_sample + update.ramp_samples > available - anchor.offset)
            return "oamd_time_overflow";
        if (units && (anchor.offset + update.start_sample) / samples_per_unit >= *units - anchor.au)
            return "oamd_update_out_of_range";
    }
    for (unsigned i = 0; i < objects.updates.size(); ++i) {
        const auto& update = objects.updates[i];
        const auto delay = anchor.offset + update.start_sample;
        const auto begin = anchor.sample + delay;
        last_target = std::max(last_target, anchor.au + delay / samples_per_unit);
        std::cout << R"({"type":")" << (units ? "external_oamd_update" : "embedded_oamd_update")
                  << R"(","anchor_au":)" << anchor.au
                  << R"(,"anchor_sample":)" << anchor.sample
                  << R"(,"sample_offset":)" << anchor.offset
                  << R"(,"oamd_sample_offset":)" << objects.sample_offset
                  << R"(,"block_offset_factor":)" << update.block_offset_factor
                  << R"(,"update_index":)" << i
                  << R"(,"begin_sample":)" << begin
                  << R"(,"end_sample":)" << begin + update.ramp_samples
                  << R"(,"ramp_samples":)" << update.ramp_samples
                  << R"(,"target_au":)" << anchor.au + delay / samples_per_unit
                  << R"(,"active_columns":[)";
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

void report_metadata(const TruehdOamd& data, std::uint64_t au, std::uint64_t sample) {
    std::cout << R"({"type":"embedded_oamd","au":)" << au
              << R"(,"output_sample":)" << sample
              << R"(,"payload_bytes":)" << data.frame.payload.size()
              << R"(,"slot_count":)" << data.frame.program.slots.size()
              << R"(,"key_id":)" << data.key_id
              << R"(,"protection_codes":[)" << unsigned(data.primary_code) << ',' << unsigned(data.secondary_code)
              << R"(],"protection_verified":false,"sample_offset":)";
    if (data.config.sample_offset) std::cout << *data.config.sample_offset;
    else std::cout << "null";
    std::cout << "}\n";
}

constexpr auto usage =
    "ooa_truehd_probe [--units] [--require-fourth | --require-dynamic]\n"
    "                 [--embedded-oamd | --oamd payload.bin [--anchor-au N --sample-offset S]] input.thd\n"
    "Inspect TrueHD FBA file headers as JSON Lines. No PCM decoding.\n"
#ifdef OOA_TRUEHD_CONTAINERS
    "MKV/MP4: --stream N selects a zero-based stream. MKV: --segment N selects a clock segment.\n"
#endif
    "--units includes minor syncs. --oamd compares declared slots against one raw OAMD payload.\n"
    "--embedded-oamd requires a matching in-band Evolution v0 payload and reports explicit offsets.\n"
    "At 48 kHz, time external updates relative to AU N (zero-based, including minor syncs)\n"
    "plus S samples (nonnegative). The caller supplies both the payload and its timing.\n";
} // namespace

int main(int argc, char** argv) try {
    TruehdRange selection;
    bool all_units = false, require_fourth = false, require_dynamic = false, embedded = false;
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
        else if (arg == "--require-fourth") require_fourth = true;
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
        (anchor_au && !oamd)) {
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
    std::uint64_t payloads{}, last_target{};
    std::uint64_t units{}, majors{}, last_major{}, prefix{};
    std::optional<Anchor> anchor;
    TruehdInput source(input, path, selection);
    // The probe reports each coded AU once, even where MP4 edits replay it.
    source.skip_replays();
    const auto stream = source.stream_index();
    for (;;) {
        auto bytes = source.next();
        if (bytes.empty()) break;
        // §5.2 gives priority to a major sync at byte 4 even if the length word
        // resembles the optional timestamp. Preserve the timestamp as raw hex.
        constexpr std::array<std::uint8_t, 4> fba{0xf8, 0x72, 0x6f, 0xba};
        if (!stream && !units && bytes.size() >= 2 && bytes[0] == 1 && bytes[1] == 0x10 &&
            (bytes.size() < 8 || !std::equal(fba.begin(), fba.end(), bytes.begin() + 4))) {
            if (bytes.size() < 16) return fail("short_timestamp", 0);
            constexpr auto digits = "0123456789abcdef";
            std::cout << R"({"type":"timestamp","raw":")";
            for (auto byte : bytes.first(16)) std::cout << digits[byte >> 4] << digits[byte & 15];
            std::cout << "\"}\n";
            prefix = 16;
            bytes = bytes.subspan(16);
        }
        while (!bytes.empty()) {
            auto result = probe.push(bytes);
            result.byte_offset += prefix;
            if (result.status == TruehdStatus::error) return fail(result.error, result.byte_offset);
            bytes = bytes.subspan(result.consumed_bytes);
            if (result.status == TruehdStatus::need_input) break;
            if (anchor_au == units) anchor = Anchor{units, result.unit.output_sample, *sample_offset};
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
                if ((objects || embedded) && map.sample_rate != 48000)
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
                report_metadata(data, units - 1, result.unit.output_sample);
                if (!data.config.sample_offset) continue;
                const auto* element = detail::truehd_objects(data.frame).objects;
                if (!element) continue;
                const Anchor at{units - 1, result.unit.output_sample, *data.config.sample_offset};
                const auto error = report_updates(*element, at, map.samples_per_unit, std::nullopt, last_target);
                if (!error.empty()) return fail(error, result.byte_offset);
            }
        }
    }
    const auto end = probe.finish();
    if (end.status == TruehdStatus::error) return fail(end.error, prefix + end.byte_offset);
    const auto& map = probe.presentations();
    if (embedded && !payloads) return fail("missing_embedded_oamd", prefix + end.byte_offset);
    if (embedded && last_target >= units) return fail("oamd_update_out_of_range", prefix + end.byte_offset);
    if (objects) {
        if (!anchor) return fail("missing_anchor_au", prefix + end.byte_offset);
        const auto error = report_updates(*objects, *anchor, map.samples_per_unit, units, last_target);
        if (!error.empty()) return fail(error, prefix + end.byte_offset);
    }
    std::cout << R"({"type":"summary","scope":"headers","sample_rate":)" << map.sample_rate
              << R"(,"bytes":)" << prefix + end.byte_offset
              << R"(,"access_units":)" << units << R"(,"major_syncs":)" << majors
              << R"(,"nominal_samples":)" << units * map.samples_per_unit;
    if (stream) std::cout << R"(,"stream":)" << *stream << R"(,"byte_coordinates":"elementary")";
#ifdef OOA_TRUEHD_CONTAINERS
    if (selection.segment) {
        const auto& container = source.container();
        const auto [num, den] = container.time_base();
        std::cout << R"(,"segment":)" << *selection.segment
                  << R"(,"segment_pts":)" << container.segment_pts().value()
                  << R"(,"time_base":[)" << num << ',' << den << ']';
    }
#endif
    if (embedded) std::cout << R"(,"embedded_oamd_payloads":)" << payloads;
    std::cout << R"(,"oamd_slots_checked":)" << (oamd || embedded ? "true" : "false") << "}\n";
    return std::cout.flush() ? 0 : 2;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
