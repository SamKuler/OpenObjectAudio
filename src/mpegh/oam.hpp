// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/mpegh_stream.hpp>

#include <array>
#include <optional>
#include <span>
#include <vector>

namespace ooa::mpegh {

struct ObjectSpread {
    double width, height, depth; // Degrees, degrees, linear. Uniform spread carries width alone.
    bool operator==(const ObjectSpread&) const = default;
};
struct ObjectPoint {
    double azimuth, elevation, radius, gain;
    ObjectSpread spread{};
    bool operator==(const ObjectPoint&) const = default;
};
struct PositionOffset {
    float azimuth{}, elevation{}, distance_factor{1};
};
struct ObjectRamp {
    unsigned signal, begin, end;
    ObjectPoint first, last;
};

// Each low-delay OAM element binds one object group. Intervals remain on
// the original AU clock so a trim can start halfway through a fade.
class ObjectMetadata {
public:
    static constexpr unsigned max_objects = 28; // LC Level 4 active core signals
    ObjectMetadata(unsigned bed_channels, bool allow_spread) : first_signal_(bed_channels), allow_spread_(allow_spread) {}
    [[nodiscard]] std::string_view add_group(std::span<const std::uint8_t> bytes,
        const MpeghObjectMetadata&, unsigned object_count);
    [[nodiscard]] unsigned count() const noexcept { return count_; }
    [[nodiscard]] std::uint32_t uniform_spread_mask() const noexcept { return uniform_mask_; }
    [[nodiscard]] bool uniform_spread() const noexcept { return uniform_mask_ == (1u << count_) - 1; }
    [[nodiscard]] std::span<const ObjectRamp> ramps() const noexcept { return ramps_; }

    // Commit predictors and reusable trajectories only once all OAM
    // groups and the optional HOA payload have passed validation.
    void prepare(std::span<const std::optional<BitReader>> payloads, bool independent);
    void commit();
    void check_preroll(std::span<const std::optional<BitReader>> prior,
                       std::span<const std::optional<BitReader>> current) const;
    // Apply offsets after decoding. Predictors remain in the authored
    // coordinate system and interpolation begins at the last adjusted target.
    void position(std::span<const PositionOffset> offsets);
    void reset() noexcept;

private:
    using Codes = std::array<int, 7>;
    struct Group {
        unsigned first{}, count{}, step{};
        bool priority{}, uniform{};
    };
    struct Flags {
        std::array<bool, 5> fixed{};
        bool priority_fixed{};
        bool operator==(const Flags&) const = default;
    };
    struct Predictor {
        std::array<Codes, max_objects> values{};
        std::array<Flags, max_objects> flags{}; // At most one group per signal.
        bool initialized{};
    };
    void decode_group(BitReader, bool independent, const Group&, Flags&, std::span<Codes>);
    auto schedule(const Group&) const;
    void repeat(const Group&);
    unsigned first_signal_{}, count_{}, max_updates_{};
    std::uint32_t uniform_mask_{}; // One bit per dry object, excluding bed channels.
    bool allow_spread_{};
    std::vector<Group> groups_;
    Predictor history_, pending_;
    std::vector<ObjectRamp> ramps_, authored_;
    std::vector<ObjectPoint> targets_;
};

} // namespace ooa::mpegh
