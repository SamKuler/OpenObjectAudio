// SPDX-License-Identifier: Apache-2.0
// Source-tree verification probe. Masks are DTS speaker positions (Table 6-22)
// of the coded feeds, before the sum/difference transform and inverse downmix.
#include "../src/dts/coded_input.hpp"
#include "../src/dts/core_subbands.hpp"
#include "../src/dts/speaker_masks.hpp"

#include <algorithm>
#include <fstream>
#include <iostream>
#include <optional>

namespace {
using namespace ooa;
using namespace ooa::dts;

struct Activity {
    unsigned primary{}, xbr{}, x96{}, xxch{};
};

// Decode the same AU twice from the same predictor and noise state. Removing
// XBR keeps the X96 clock, channel sets, and both predictors intact.
Activity measure(CoreSubbands& decoder, const DtsAccessUnitResult& au, std::span<const std::uint8_t> packet) {
    if (!au.has_core() || au.hd.requires_presentation())
        throw std::string_view("expected one complete Core with one HRA presentation");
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
    Activity result;
    const auto primary = core_primary_order(frame.audio_mode).size();
    for (unsigned c = 0; c < base.channels.size(); ++c) {
        const auto bit = hd_speaker(base.order[c]).bit;
        if (c < primary) result.primary |= bit;
        if (corrected && (base.x96.empty() ? corrected->channels[c] != base.channels[c]
                                          : corrected->x96[c] != base.x96[c]))
            result.xbr |= bit;
        // The low half of X96 already contains Core. Above band 31
        // the comparison is against a zero extension.
        if (!base.x96.empty()) {
            for (unsigned b = 0; b < frame.blocks; ++b) {
                CoreBlock96 low{};
                std::ranges::copy(base.channels[c][b], low.begin());
                if (base.x96[c][b] != low) {
                    result.x96 |= bit;
                    break;
                }
            }
        }
        if (!base.xxch.empty() && c >= primary &&
            std::ranges::any_of(base.channels[c], [](const auto& block) { return block != CoreBlock{}; }))
            result.xxch |= bit;
    }
    return result;
}
} // namespace

int main(int argc, char** argv) try {
    if (argc != 2) throw std::string_view("usage: ooa_dts_hra_activity INPUT");
    std::ifstream file(argv[1], std::ios::binary);
    if (!file) throw std::string_view("cannot open DTS input");
    if (const auto header = read_hd_file(file)) {
        if (header->count != 1) throw std::string_view("expected a single DTS-HD programme");
        const auto& title = header->presentations[0];
        std::cout << R"({"sample_rate":)" << title.rate << R"(,"delay":)" << title.delay
                  << R"(,"samples":)" << title.samples << "}\n";
    } else {
        std::cout << "null\n";
    }
    CodedInput input(argv[1]);
    CoreSubbands decoder;
    ExssStatics statics;
    while (input.next()) {
        const auto unit = input.parse([&](auto b, bool end) { return inspect_exss_chain(b, end, statics); });
        const auto result = measure(decoder, unit, input.view().first(unit.consumed_bytes));
        std::cout << R"({"offset":)" << input.offset << R"(,"primary":)" << result.primary
                  << R"(,"xbr":)" << result.xbr << R"(,"x96":)" << result.x96
                  << R"(,"xxch":)" << result.xxch << "}\n";
        input.advance(unit.consumed_bytes);
    }
    return 0;
} catch (std::string_view error) {
    std::cerr << error << '\n';
    return 1;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
