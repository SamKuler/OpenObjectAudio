// SPDX-License-Identifier: Apache-2.0
// Source-tree verification probe. Masks are DTS speaker positions (Table 6-22)
// of the coded feeds, before the sum/difference transform and inverse downmix.
#include "../src/dts/coded_input.hpp"
#include "../src/dts/core_span.hpp"
#include "../src/dts/core_subbands.hpp"
#include "../src/dts/speaker_masks.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <iostream>
#include <optional>
#include <vector>

namespace {
using namespace ooa;
using namespace ooa::dts;

struct Activity {
    unsigned primary{}, active_primary{}, xbr{}, x96{}, xxch{};
};

using Bytes = std::span<const std::uint8_t>;

CoreExtensions extensions(const DtsAccessUnitResult& au, Bytes packet) {
    CoreExtensions parts;
    for (const auto& component : std::span(au.asset().components).first(au.asset().component_count)) {
        const auto bytes = packet.subspan(au.exss_offset + component.byte_offset, component.byte_count);
        switch (component.kind) {
        case DtsHdComponentKind::xbr: parts.xbr = bytes; break;
        case DtsHdComponentKind::x96: parts.x96 = bytes; break;
        case DtsHdComponentKind::xxch: parts.xxch = bytes; break;
        case DtsHdComponentKind::core: break;
        default: throw std::string_view("expected HRA components");
        }
    }
    return parts;
}

Activity measure(unsigned mode, const CoreBands& base, const std::optional<CoreBands>& corrected = {}) {
    Activity result;
    const auto primary = core_primary_order(mode).size();
    const auto& final = corrected ? *corrected : base;
    const auto active = [](const auto& plane) {
        return std::ranges::any_of(plane, [](const auto& block) {
            return std::ranges::any_of(block, [](auto sample) { return sample != 0; });
        });
    };
    for (unsigned c = 0; c < base.channels.size(); ++c) {
        const auto bit = hd_speaker(base.order[c]).bit;
        if (c < primary) {
            result.primary |= bit;
            // Test the actual matrix input. Synthesis tails can outlast a coded pulse.
            if (final.x96.empty() ? active(final.channels[c]) : active(final.x96[c]))
                result.active_primary |= bit;
        }
        if (corrected && (base.x96.empty() ? corrected->channels[c] != base.channels[c]
                                          : corrected->x96[c] != base.x96[c]))
            result.xbr |= bit;
        // The low half of X96 already contains Core. Above band 31
        // the comparison is against a zero extension.
        if (!base.x96.empty()) {
            for (unsigned b = 0; b < base.channels[c].size(); ++b) {
                CoreBlock96 low{};
                std::ranges::copy(base.channels[c][b], low.begin());
                if (base.x96[c][b] != low) {
                    result.x96 |= bit;
                    break;
                }
            }
        }
        if (!base.xxch.empty() && c >= primary && active(base.channels[c]))
            result.xxch |= bit;
    }
    return result;
}

// Removing XBR from a copy of the same AU keeps the X96 clock,
// channel sets, prediction history and noise state intact.
Activity complete(CoreSubbands& decoder, const DtsAccessUnitResult& au, CoreExtensions parts) {
    const auto& frame = au.core;
    CoreExtension ext = CoreExtension::none;
    if (hra_uses_x96(au.asset())) ext = CoreExtension::x96;
    else if (frame.extension_present && frame.extension_id == 6) ext = CoreExtension::xxch;
    else if (frame.extension_present && frame.extension_id == 0) ext = CoreExtension::xch;

    std::optional<CoreBands> corrected;
    if (!parts.xbr.empty()) {
        corrected = CoreSubbands(decoder).decode(frame, ext, parts);
        parts.xbr = {};
    }
    const auto base = decoder.decode(frame, ext, parts);
    return measure(frame.audio_mode, base, corrected);
}

void report(std::uint64_t offset, Activity result, const DtsFrame* window = nullptr, unsigned count = 1) {
    std::cout << R"({"offset":)" << offset << R"(,"primary":)" << result.primary
              << R"(,"active_primary":)" << result.active_primary
              << R"(,"xbr":)" << result.xbr << R"(,"x96":)" << result.x96 << R"(,"xxch":)" << result.xxch;
    if (window) {
        // inspect sees the physical AU, which can carry a different outer
        // Core. Use the selected embedded header, including raw SUMF on AMODE 3.
        const auto flags = core_pair_flags(*window);
        std::cout << R"(,"core_window":{"audio_mode":)" << window->audio_mode
                  << R"(,"core_samples":)" << window->samples / count
                  << R"(,"core_rate_hz":)" << window->sample_rate
                  << R"(,"sumf":)" << std::boolalpha << flags.sumf << R"(,"sums":)" << flags.sums << '}';
    }
    std::cout << "}\n";
}

struct Interval {
    std::uint64_t offset;
    std::vector<std::uint8_t> xxch;
};

} // namespace

int main(int argc, char** argv) try {
    constexpr std::string_view usage = "usage: ooa_dts_hra_activity INPUT [--joint-coding local|dca] "
                                       "[--presentation INDEX] [--coded-stream INDEX]";
    if (argc < 2 || argc % 2) throw usage;
    auto coding = core::JointCoding::automatic;
    std::optional<unsigned> presentation, stream;
    for (int i = 2; i < argc; i += 2) {
        const std::string_view key(argv[i]), value(argv[i + 1]);
        if (key == "--joint-coding" && coding == core::JointCoding::automatic) {
            if (value == "local") coding = core::JointCoding::local;
            else if (value == "dca") coding = core::JointCoding::dca;
            else throw usage;
        } else {
            unsigned index;
            const auto end = value.data() + value.size();
            const auto parsed = std::from_chars(value.data(), end, index);
            if (parsed.ec != std::errc{} || parsed.ptr != end) throw usage;
            if (key == "--presentation" && !presentation && index < 8) presentation = index;
            else if (key == "--coded-stream" && !stream) stream = index;
            else throw usage;
        }
    }
    CodedInput input(argv[1], stream);
    std::optional<HdFile> header;
    if (!stream) {
        std::ifstream file(argv[1], std::ios::binary);
        header = read_hd_file(file);
    }
    if (header) {
        const auto index = presentation.value_or(0);
        if (index >= header->count || (!presentation && header->count > 1))
            throw std::string_view("expected a DTS-HD presentation index");
        const auto& title = header->presentations[index];
        std::cout << R"({"sample_rate":)" << title.rate << R"(,"delay":)" << title.delay
                  << R"(,"samples":)" << title.samples << "}\n";
    } else {
        std::cout << "null\n";
    }
    ExssSelection selection{input.core_selection(presentation)};
    CoreSubbands decoder(coding);
    CoreSpan span;
    std::vector<Interval> intervals;
    while (input.next()) {
        auto unit = input.parse([&](auto b, bool end) { return inspect_exss_chain(b, end, selection.statics); });
        const auto packet = input.view().first(unit.consumed_bytes);
        if (const auto error = selection.apply(unit, packet); !error.empty()) throw error;
        const auto parts = extensions(unit, packet);
        const bool split = !unit.has_core();
        if (split && unit.asset().component_mask != 0x50)
            throw std::string_view("expected one Core or a fragmented Core with XXCH");
        if (const auto error = span.push(unit, packet); !error.empty()) throw error;
        if (!split) {
            report(input.offset, complete(decoder, unit, parts), unit.core.in_exss ? &unit.core : nullptr);
        } else {
            // Construction 20 carries a separate XXCH for each ExSS interval.
            // CoreSpan bounds the group and checks its clock before decoding.
            intervals.push_back({input.offset, {parts.xxch.begin(), parts.xxch.end()}});
            if (!span.pending()) {
                const auto count = static_cast<unsigned>(intervals.size());
                std::vector<Bytes> rear;
                for (const auto& interval : intervals) rear.emplace_back(interval.xxch);
                const auto windows = decoder.decode_windows(unit.core, count, rear);
                for (unsigned i = 0; i < count; ++i)
                    report(intervals[i].offset, measure(unit.core.audio_mode, windows[i]), &unit.core, count);
                intervals.clear();
            }
        }
        input.advance(unit.consumed_bytes);
    }
    if (span.pending()) throw std::string_view("incomplete DTS Core window");
    return 0;
} catch (std::string_view error) {
    std::cerr << error << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
