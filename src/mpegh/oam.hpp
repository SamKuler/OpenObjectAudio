// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/mpegh_stream.hpp>

#include <array>
#include <span>
#include <vector>

namespace ooa::mpegh {

struct ObjectSpread {
    double width, height, depth; // Degrees, degrees, linear. Uniform spread carries width alone.
};
struct ObjectPoint {
    double azimuth, elevation, radius, gain;
    ObjectSpread spread{};
};
struct PositionOffset {
    float azimuth{}, elevation{}, distance_factor{1};
};
struct ObjectRamp {
    unsigned signal, begin, end;
    ObjectPoint first, last;
};

// A low-delay OAM element binds one object group. Intervals remain on
// the original AU clock so a trim can start halfway through a fade.
class ObjectMetadata {
public:
    static constexpr unsigned max_objects = 28; // LC Level 4 active core signals
    [[nodiscard]] std::string_view configure(std::span<const std::uint8_t> bytes,
        const MpeghObjectMetadata&, unsigned bed_channels, unsigned object_count, bool allow_spread = false);
    [[nodiscard]] unsigned count() const noexcept { return count_; }
    [[nodiscard]] bool uniform_spread() const noexcept { return uniform_spread_; }
    [[nodiscard]] std::span<const ObjectRamp> ramps() const noexcept { return ramps_; }

    // Called within the FD parser's bit-error boundary. Defer history
    // updates until all audio elements and AU padding have been read.
    void decode(BitReader, bool independent);
    void repeat();
    // Apply offsets after decoding. Predictors remain in the authored
    // coordinate system and interpolation begins at the last adjusted target.
    void position(std::span<const PositionOffset> offsets);
    void reset() noexcept;

private:
    using Codes = std::array<int, 7>;
    struct Predictor {
        std::array<Codes, max_objects> values{};
        std::array<bool, 5> fixed{};
        bool priority_fixed{};
        bool initialized{};
    };
    unsigned first_signal_{}, count_{}, step_{};
    bool has_priority_{}, uniform_spread_{}, allow_spread_{};
    Predictor history_;
    std::vector<ObjectRamp> ramps_, authored_;
    std::vector<ObjectPoint> targets_;
};

} // namespace ooa::mpegh
