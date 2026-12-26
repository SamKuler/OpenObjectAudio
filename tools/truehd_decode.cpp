// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_decoder.hpp>
#include "truehd_file.hpp"
#include "truehd_slots.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <iostream>
#include <memory>
#include <numeric>
#include <string_view>

namespace {
constexpr auto usage = "ooa truehd decode [--presentation 0|1|2|3] [--start-sample N] [--frames N] input output.s24le\n"
    "MKV/MP4: --stream N selects a zero-based stream. MKV: --segment N selects a clock segment.\n"
    "Decode aligned TrueHD audio to interleaved signed 24-bit PCM at its source rate.\n"
    "0/1/2 select compatibility audio. 3 exports 48 or 96 kHz fourth-presentation signals in declared slot order.\n"
    "Four-substream inputs require an explicit selection. Compatibility channels follow FFmpeg order.\n";

// Raw s24le has no channel mask. Match FFmpeg's native channel order and
// report the exact labels used for the exported columns.
struct RawChannel {
    ooa::SpeakerRole role;
    const char* name;
};

constexpr auto raw_channels() {
    using enum ooa::SpeakerRole;
    return std::to_array<RawChannel>({
        {front_left, "FL"}, {front_right, "FR"}, {centre, "FC"}, {lfe, "LFE"},
        {rear_left, "BL"}, {rear_right, "BR"}, {front_left_of_centre, "FLC"},
        {front_right_of_centre, "FRC"}, {back_centre, "BC"},
        {side_left, "SL"}, {side_right, "SR"}, {surround_left, "SL"}, {surround_right, "SR"},
        {top_centre, "TC"}, {top_front_left, "TFL"}, {top_front_centre, "TFC"},
        {top_front_right, "TFR"}, {wide_left, "WL"}, {wide_right, "WR"},
        {surround_direct_left, "SDL"}, {surround_direct_right, "SDR"}, {lfe2, "LFE2"},
        {top_side_left, "TSL"}, {top_side_right, "TSR"}
    });
}

bool decode(TruehdInput& input, std::FILE* output, ooa::TruehdPresentation presentation) {
    auto decoder = std::make_unique<ooa::TruehdDecoder>(presentation);
    std::array<std::uint8_t, ooa::TruehdPcmResult::max_frames * ooa::TruehdPcmResult::max_channels * 3> packed;
    std::array<unsigned, ooa::TruehdPcmResult::max_channels> order{};
    std::iota(order.begin(), order.end(), 0U);
    std::array<const char*, ooa::TruehdPcmResult::max_channels> names{};
    std::span<const ooa::SpeakerRole> speakers;
    std::vector<ooa::OamdSlot> slots;
    unsigned index = 0, rate = 0;
    const auto failed = [&](const ooa::TruehdPcmResult& result) {
        std::cerr << "TrueHD AU at byte " << input.timestamp().size() + result.byte_offset
                  << ": " << result.error << '\n';
        return false;
    };
    const auto fill = [&](unsigned count) {
        packed.fill(0);
        const auto channels = slots.empty() ? speakers.size() : slots.size();
        for (std::size_t left = count * channels * 3; left;) {
            const auto size = std::min(left, packed.size());
            if (std::fwrite(packed.data(), 1, size, output) != size) {
                std::cerr << "PCM write error\n";
                return false;
            }
            left -= size;
        }
        return true;
    };
    const auto consume = [&](const ooa::TruehdPcmResult& result) {
        if (speakers.empty() && slots.empty()) {
            slots = result.fourth_slots;
            speakers = result.speakers;
            index = result.presentation;
            rate = result.sample_rate;
            input.output_format(result.channels * 3);
            unsigned column = 0;
            for (const auto& [role, name] : raw_channels()) {
                const auto source = std::ranges::find(speakers, role);
                if (source == speakers.end()) continue;
                order[column] = static_cast<unsigned>(source - speakers.begin());
                names[column++] = name;
            }
            if (column != speakers.size()) {
                std::cerr << "Unknown TrueHD compatibility channel\n";
                return false;
            }
        }
        return input.select(result.frames, [&](unsigned first, unsigned count) {
            unsigned size = 0;
            for (unsigned i = first; i < first + count; ++i) {
                for (unsigned j = 0; j < result.channels; ++j) {
                    const auto sample = static_cast<std::uint32_t>(result.pcm[i * result.channels + order[j]]);
                    for (unsigned k = 0; k < 24; k += 8)
                        packed[size++] = static_cast<std::uint8_t>(sample >> k);
                }
            }
            if (std::fwrite(packed.data(), 1, size, output) != size) {
                std::cerr << "PCM write error\n";
                return false;
            }
            return true;
        }, fill);
    };
    const auto copy = [](const ooa::TruehdDecoder& from) { return std::make_unique<ooa::TruehdDecoder>(from); };
    if (!truehd_blocks(input, decoder, copy, consume, failed, [](auto&) { return true; })) return false;
    if (!input.finish_silence(fill)) return false;
    const auto frames = input.written();
    std::cout << rate << " Hz, " << (slots.empty() ? speakers.size() : slots.size()) << " channels, " << frames
              << " frames, presentation " << index << ',';
    for (unsigned j = 0; j < speakers.size(); ++j) std::cout << ' ' << names[j];
    for (const auto& slot : slots) {
        std::cout << ' ';
        write_truehd_slot(slot);
    }
    std::cout << '\n';
    report_replays(input);
    return true;
}
} // namespace

int ooa_truehd_decode_main(int argc, char** argv) {
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::cout << usage;
        return 0;
    }
    auto presentation = ooa::TruehdPresentation::automatic;
    TruehdRange range;
    if (argc < 3 || argc % 2 == 0) {
        std::cerr << usage;
        return 2;
    }
    for (int i = 1; i < argc - 2; i += 2) {
        const std::string_view key(argv[i]), value(argv[i + 1]);
        if (key == "--presentation" && presentation == ooa::TruehdPresentation::automatic &&
            value.size() == 1 && value[0] >= '0' && value[0] <= '3')
            presentation = static_cast<ooa::TruehdPresentation>(value[0] - '0');
        else if (!range.parse(key, value)) {
            std::cerr << usage;
            return 2;
        }
    }
    return truehd_file(argv[argc - 2], argv[argc - 1], range, [&](TruehdInput& input, std::FILE* output) {
        return decode(input, output, presentation);
    });
}
