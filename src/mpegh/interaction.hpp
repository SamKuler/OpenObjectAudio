// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "oam.hpp"

#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::mpegh {

struct InteractionOptions {
    bool positions{};
    std::optional<unsigned> downmix_id{};
};

struct InteractionControl {
    unsigned id{};
    bool switch_group{};
    std::optional<bool> on{};
    std::optional<unsigned> member{}; // Group ID within the switch.
    std::optional<PositionOffset> position{};
    std::optional<float> gain_db{}; // Absolute adjustment to the decoded signal.
};

struct InteractionState {
    bool on{}, selected{}; // A switch retains its selection while off.
    bool allow_on_off{}, allow_member{}, allow_gain{};
    float gain_db{}, min_gain_db{}, max_gain_db{};
    std::optional<unsigned> switch_id{};
    bool allow_position{};
    PositionOffset position{}, minimum{}, maximum{};
};

struct UserInteraction;

// Worker-thread selection on the logical signals restored by FdChannels.
// configure consumes a parsed scene and starts with the lowest preset ID.
// select replaces all overrides. A missing preset restores directory defaults.
class Interaction {
public:
    [[nodiscard]] std::string_view configure(unsigned level, unsigned bed_channels, unsigned objects,
                                              unsigned hoa_channels, const MpeghScene&, InteractionOptions);
    [[nodiscard]] std::string_view select(std::optional<unsigned> preset_id,
                                          std::span<const InteractionControl> overrides);
    [[nodiscard]] std::string_view receive(const MhasPacket&);
    [[nodiscard]] std::optional<unsigned> initial_preset_id() const noexcept;
    [[nodiscard]] const MpeghScene& scene() const noexcept { return scene_; }
    [[nodiscard]] std::optional<unsigned> preset_id() const noexcept { return preset_id_; }
    [[nodiscard]] std::span<const InteractionState> states() const noexcept { return states_; }
    [[nodiscard]] std::span<const PositionOffset> offsets() const noexcept { return offsets_; }
    [[nodiscard]] const auto& gains() const noexcept { return gains_; }

private:
    std::string_view apply(std::optional<unsigned> preset_id, std::span<const InteractionControl> overrides,
                           const UserInteraction* packet);
    MpeghScene scene_;
    std::optional<unsigned> downmix_id_;
    unsigned first_hoa_{}; // End of the bed and object prefix, also the optional field's MAE ID.
    std::vector<PositionOffset> offsets_; // Full-band objects, excluding the preceding bed.
    std::optional<unsigned> preset_id_;
    std::vector<InteractionState> states_; // Directory group order.
    std::vector<float> gains_; // Logical PCM channel order.
};

} // namespace ooa::mpegh
