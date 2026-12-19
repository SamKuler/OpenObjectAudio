// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_decoder.hpp>
#include "truehd_file.hpp"
#include "truehd_slots.hpp"

#include <array>
#include <cstdio>
#include <iostream>
#include <memory>
#include <numeric>
#include <string_view>

namespace {
constexpr auto usage = "ooa_truehd_decode [--presentation 0|1|2|3] [--start-sample N] [--frames N] input output.s24le\n"
#ifdef OOA_TRUEHD_CONTAINERS
    "MKV/MP4: --stream N selects a zero-based stream. MKV: --segment N selects a clock segment.\n"
#endif
    "Decode aligned TrueHD audio to interleaved signed 24-bit PCM at its source rate.\n"
    "0/1/2 select compatibility audio. 3 exports fourth-presentation signals in declared slot order.\n"
    "Four-substream inputs require an explicit selection. 7.1 files use rear before side.\n";

const char* name(ooa::SpeakerRole role) {
    using enum ooa::SpeakerRole;
    switch (role) {
    case front_left: return "FL";
    case front_right: return "FR";
    case centre: return "FC";
    case lfe: return "LFE";
    case side_left:
    case surround_left: return "SL";
    case side_right:
    case surround_right: return "SR";
    case rear_left: return "BL";
    case rear_right: return "BR";
    case top_front_left: return "TFL";
    case top_front_right: return "TFR";
    case top_side_left: return "TSL";
    case top_side_right: return "TSR";
    default: return "?";
    }
}

bool decode(TruehdInput& input, std::FILE* output, ooa::TruehdPresentation presentation) {
    auto decoder = std::make_unique<ooa::TruehdDecoder>(presentation);
    std::array<std::uint8_t, ooa::TruehdPcmResult::max_frames * ooa::TruehdPcmResult::max_channels * 3> packed;
    std::array<unsigned, ooa::TruehdPcmResult::max_channels> order{};
    std::iota(order.begin(), order.end(), 0U);
    std::span<const ooa::SpeakerRole> speakers;
    std::vector<ooa::OamdSlot> slots;
    unsigned index = 0, rate = 0;
    const auto failed = [](const ooa::TruehdPcmResult& result) {
        std::cerr << "TrueHD AU at byte " << result.byte_offset << ": " << result.error << '\n';
        return false;
    };
    const auto consume = [&](const ooa::TruehdPcmResult& result) {
        if (speakers.empty() && slots.empty()) {
            slots = result.fourth_slots;
            speakers = result.speakers;
            index = result.presentation;
            rate = result.sample_rate;
            // Raw 7.1 consumers conventionally read BL/BR before SL/SR.
            if (speakers.size() == 8 && speakers[6] == ooa::SpeakerRole::rear_left)
                order = {0, 1, 2, 3, 6, 7, 4, 5};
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
        }, [&](unsigned count) {
            packed.fill(0);
            for (std::size_t left = std::size_t{count} * result.channels * 3; left;) {
                const auto size = std::min(left, packed.size());
                if (std::fwrite(packed.data(), 1, size, output) != size) {
                    std::cerr << "PCM write error\n";
                    return false;
                }
                left -= size;
            }
            return true;
        });
    };
    const auto copy = [](const ooa::TruehdDecoder& from) { return std::make_unique<ooa::TruehdDecoder>(from); };
    if (!truehd_blocks(input, decoder, copy, consume, failed, [](auto&) { return true; })) return false;
    const auto frames = input.written();
    std::cout << rate << " Hz, " << (slots.empty() ? speakers.size() : slots.size()) << " channels, " << frames
              << " frames, presentation " << index << ',';
    for (unsigned j = 0; j < speakers.size(); ++j) std::cout << ' ' << name(speakers[order[j]]);
    for (const auto& slot : slots) {
        std::cout << ' ';
        write_truehd_slot(slot);
    }
    std::cout << '\n';
    report_replays(input);
    return true;
}
} // namespace

int main(int argc, char** argv) {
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
