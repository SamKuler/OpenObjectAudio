// SPDX-License-Identifier: Apache-2.0
#include "oam.hpp"

#include <algorithm>
#include <cmath>

namespace ooa::mpegh {
namespace {
using namespace std::string_view_literals;

unsigned read(BitReader& bits, unsigned n) {
    std::uint64_t value;
    if (!bits.read(n, value)) throw "truncated MPEG-H object metadata"sv;
    return static_cast<unsigned>(value);
}

void padding(BitReader& bits) {
    if (bits.remaining_bits() >= 8 || read(bits, static_cast<unsigned>(bits.remaining_bits())))
        throw "invalid MPEG-H object metadata padding"sv;
}

// Low-delay position, gain and spread precede optional priority.
// Radius and spread have unsigned absolute values. All changes are signed.
enum Field : unsigned { azimuth, elevation, radius, gain, spread, height, depth };
constexpr unsigned widths[]{8, 6, 4, 7, 7, 5, 4};

int signed_code(BitReader& bits, unsigned n) {
    const int raw = static_cast<int>(read(bits, n));
    const int sign = 1 << (n - 1);
    return (raw ^ sign) - sign;
}

int absolute_value(BitReader& bits, unsigned field) {
    return field == radius || field >= spread ? static_cast<int>(read(bits, widths[field]))
                                              : signed_code(bits, widths[field]);
}

ObjectPoint point(const std::array<int, 7>& q, bool allow_spread) {
    if (!allow_spread && q[spread]) throw "unsupported MPEG-H object spread"sv;
    if (q[spread] < 0 || q[spread] > 120 || q[height] < 0 || q[height] > 30 ||
        q[depth] < 0 || q[depth] > 15)
        throw "unsupported MPEG-H object spread range"sv;
    if (std::abs(q[azimuth]) > 120 || std::abs(q[elevation]) > 30 ||
        q[radius] < 0 || q[radius] > 15 || q[gain] < -64 || q[gain] > 63)
        throw "unsupported MPEG-H object coordinate or gain range"sv;
    return {q[azimuth] * 1.5, q[elevation] * 3., std::exp2(q[radius] / 3.) * .5,
            std::clamp(std::pow(10., (q[gain] - 32) / 40.), .004, 5.957),
            {q[spread] * 1.5, q[height] * 3., (std::exp2(q[depth] / 3.) - 1.) * .5}};
}
} // namespace

std::string_view ObjectMetadata::configure(std::span<const std::uint8_t> bytes,
    const MpeghObjectMetadata& config, unsigned bed_channels, unsigned object_count, bool allow_spread) try {
    auto bits = *BitReader::from_range({bytes, config.bit_offset, config.bytes * 8});
    if (!read(bits, 1)) return "unsupported MPEG-H efficient object metadata";
    step_ = read(bits, 1) ? 1024 : 64 * (read(bits, 6) + 1);
    if (step_ != 256 && step_ != 512 && step_ != 1024) return "invalid MPEG-H object frame length";
    if (read(bits, 1) && read(bits, object_count)) return "unsupported MPEG-H screen-relative objects";
    has_priority_ = read(bits, 1);
    uniform_spread_ = read(bits, 1);
    if (!uniform_spread_ && !allow_spread) return "unsupported MPEG-H nonuniform spread";
    padding(bits);
    allow_spread_ = allow_spread;
    count_ = object_count;
    first_signal_ = bed_channels;
    ramps_.reserve(count_ * (1024 / step_));
    authored_.reserve(count_ * (1024 / step_));
    return {};
} catch (std::string_view message) {
    return message;
}

void ObjectMetadata::decode(BitReader bits, bool independent) {
    // ISO/IEC 23008-3, object_metadata_low_delay. Intra frames group
    // values by field. Dynamic frames update selected objects one by one.
    auto next = history_;
    const unsigned fields = uniform_spread_ ? spread + 1 : depth + 1;
    const auto shared = [&](bool& fixed) {
        fixed = count_ > 1 && read(bits, 1);
        return fixed || (count_ > 1 && read(bits, 1));
    };
    const auto update = [&] {
        if (read(bits, 1)) {
            for (unsigned f = 0; f < next.fixed.size(); ++f) {
                const bool common = shared(next.fixed[f]);
                // All spread components share one fixed/common decision.
                // Each object's entire tuple precedes the next object's width.
                const auto end = f == spread ? fields : f + 1;
                for (unsigned i = 0; i < count_; ++i)
                    for (unsigned j = f; j < end; ++j)
                        next.values[i][j] = common && i ? next.values[0][j] : absolute_value(bits, j);
            }
            // ISO/IEC 23008-9 §§5.14.8–10. All objects are delivered.
            // Only the fixed flag affects later payload boundaries.
            if (has_priority_) {
                const auto priorities = shared(next.priority_fixed) ? 1u : count_;
                if (!bits.skip(3 * priorities)) throw "truncated MPEG-H object priority"sv;
            }
            return;
        }
        if (independent || !next.initialized) throw "invalid differential MPEG-H object entry"sv;
        const bool absolute = read(bits, 1);
        for (unsigned i = 0; i < count_; ++i) {
            if (!read(bits, 1)) continue;
            // Fraunhofer and the Ittiam writer disagree on the order
            // and widths of absolute nonuniform spread with priority.
            if (absolute && has_priority_ && !uniform_spread_ && !next.fixed[spread])
                throw "unsupported MPEG-H absolute nonuniform spread with priority"sv;
            auto& q = next.values[i];
            const auto width = absolute ? 0 : read(bits, 3) + 2;
            for (unsigned f = 0; f < fields; ++f) {
                if (next.fixed[f < spread ? f : spread]) {
                    // Fraunhofer get_dframe and Ittiam impeghd_single_dyn_obj_md
                    // reset fixed position and gain codes on this object only.
                    // Their fixed spread histories diverge.
                    if (!absolute) continue;
                    if (f >= spread && q[f]) throw "unsupported MPEG-H fixed spread refresh"sv;
                    q[f] = 0;
                } else if (absolute) {
                    q[f] = absolute_value(bits, f);
                } else if (read(bits, 1)) {
                    q[f] += signed_code(bits, std::min(width, widths[f] + 1));
                }
            }
            if (has_priority_ && !next.priority_fixed) {
                if (absolute) (void)read(bits, 3);
                else if (read(bits, 1)) (void)read(bits, std::min(width, 4u));
            }
        }
    };

    // A present subframe supplies its final target. Interpolate over
    // skipped interior slots and hold the last target through the tail.
    ramps_.clear();
    unsigned begin = 0;
    for (unsigned end = step_; end <= 1024; end += step_) {
        const bool present = step_ == 1024 || read(bits, 1);
        if (!present && end != 1024) continue;
        if (!present && !begin) throw "empty MPEG-H object frame"sv;
        if (present) update();
        for (unsigned i = 0; i < count_; ++i) {
            const auto last = point(next.values[i], allow_spread_);
            const auto first = begin ? ramps_[ramps_.size() - count_].last
                : history_.initialized ? point(history_.values[i], allow_spread_) : last;
            ramps_.push_back({first_signal_ + i, begin, end, first, last});
        }
        next.initialized = true;
        begin = end;
    }
    padding(bits);
    history_ = next;
    authored_ = ramps_;
}

// An absent or empty OAM on a dependent AU repeats the decoded target
// schedule, including skipped slots. Only its entry point changes. Keep
// the unadjusted targets so the current MAE offsets apply exactly once.
void ObjectMetadata::repeat() {
    if (authored_.empty()) throw "unsupported missing MPEG-H metadata element"sv;
    ramps_ = authored_;
    for (unsigned i = 0; i < count_; ++i)
        ramps_[i].first = ramps_[ramps_.size() - count_ + i].last;
}

void ObjectMetadata::position(std::span<const PositionOffset> offsets) {
    // Each ramp ends at an OAM target. Carry its adjusted endpoint across
    // AU boundaries, including pre-roll and samples hidden by truncation.
    const bool cold = targets_.empty();
    if (cold) targets_.resize(count_);
    for (auto& ramp : ramps_) {
        const auto i = ramp.signal - first_signal_;
        auto& target = ramp.last;
        const auto offset = offsets[i];
        target.azimuth += offset.azimuth;
        target.elevation += offset.elevation;
        target.radius *= offset.distance_factor;
        // Reflect through a pole before reducing to the principal azimuth.
        if (std::abs(target.elevation) > 90.) {
            target.elevation = std::copysign(180., target.elevation) - target.elevation;
            target.azimuth += 180.;
        }
        if (target.azimuth > 180.) target.azimuth -= 360.;
        if (target.azimuth < -180.) target.azimuth += 360.;
        ramp.first = cold && ramp.begin == 0 ? target : targets_[i];
        targets_[i] = target;
    }
}

void ObjectMetadata::reset() noexcept {
    history_ = {};
    ramps_.clear();
    authored_.clear();
    targets_.clear();
}

} // namespace ooa::mpegh
