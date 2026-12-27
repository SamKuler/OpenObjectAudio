// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "metadata.hpp"

namespace cli {
inline constexpr int truehd_rates[]{44100, 48000, 88200, 96000, 176400, 192000};
inline constexpr int truehd_fourth_rates[]{48000, 96000};
bool truehd_rate_supported(const ooa_api_v1& api, int rate);
bool truehd_fourth_rate_supported(const ooa_api_v1& api, int rate);
bool truehd_speaker_rate_supported(const ooa_api_v1& api, int rate, uint32_t clock = 0);
enum class TruehdSource { other, raw, container };
TruehdSource truehd_source(const std::filesystem::path& input, std::optional<unsigned> stream,
                           bool listing, bool available);
struct TruehdRequest {
    std::string command, input, output, target, layout_file, head_poses, binaural_sofa;
    std::optional<unsigned> stream, segment;
    bool overwrite;
    ooa_truehd_config config;
};
void truehd_consume(const ooa_api_v1& api, const TruehdRequest& request, TruehdSource source);
} // namespace cli
