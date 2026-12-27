// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/mhas_probe.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace ooa {

struct MpeghEarconPcm {
    unsigned sample_rate{48000}, channels{}, frames{}; // Retained samples per signal.
    std::array<unsigned, 2> signal_ids{}, speakers{}; // First channels entries, in CICP speaker order.
    unsigned loudness_code{};
    std::optional<unsigned> attenuation_code{}; // Applies to the accompanying program when mixed.
    bool last{};
    std::uint16_t fixed_frames{}; // Nominal count before end trim, zero for per-packet lengths.
    std::uint64_t info_offset{}, config_offset{}, data_offset{}; // MHAS packet headers.
    std::vector<std::int16_t> samples{}; // Interleaved signed PCM, before gain or mixing.
};

struct MpeghEarconEvent {
    std::string_view error{};
    std::optional<MpeghEarconPcm> pcm{}; // Only on PACTYP_PCMDATA.
};

// Worker-thread extraction of fixed and variable ATSC A/342-3 A.6 cues on label
// 2049. Pass all packet_ready packets in stream order, including main frames.
// Errors preserve the last accepted state. Events own their sample data.
class MpeghEarcons {
public:
    [[nodiscard]] static constexpr bool handles(const MhasPacket& packet) noexcept {
        return packet.label == 2049 &&
               (packet.type == 19 || packet.type == 20 || packet.type == 17 || packet.type == 21);
    }
    // Inspection keeps the frame description and skips unpacking the samples.
    [[nodiscard]] MpeghEarconEvent push(const MhasPacket& packet, std::uint64_t offset, bool extract = true);
    // Advance the same sequence checks without allocating PCM for a dry programme.
    [[nodiscard]] std::string_view validate(const MhasPacket& packet, std::uint64_t offset);
    [[nodiscard]] std::string_view finish_frame() const noexcept;
    [[nodiscard]] std::string_view finish() const noexcept;

private:
    enum class Stage { info, config, data, last_data };
    struct Config {
        unsigned loudness{}, mode{};
        std::uint16_t attenuation{}, fixed_frames{};
        bool operator==(const Config&) const = default;
    };
    Stage stage_{Stage::info};
    bool pcm_since_main_{};
    std::uint16_t trim_end_{};
    unsigned channels_{};
    std::array<unsigned, 2> ids_{};
    std::optional<Config> config_{}; // Persist until the last PCM data packet.
    std::uint64_t info_offset_{}, config_offset_{};
};

} // namespace ooa
