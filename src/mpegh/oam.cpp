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

std::string_view ObjectMetadata::add_group(std::span<const std::uint8_t> bytes,
    const MpeghObjectMetadata& config, unsigned object_count) try {
    auto bits = *BitReader::from_range({bytes, config.bit_offset, config.bytes * 8});
    if (!read(bits, 1)) return "unsupported MPEG-H efficient object metadata";
    const auto step = read(bits, 1) ? 1024 : 64 * (read(bits, 6) + 1);
    if (step != 256 && step != 512 && step != 1024) return "invalid MPEG-H object frame length";
    if (read(bits, 1) && read(bits, object_count)) return "unsupported MPEG-H screen-relative objects";
    const bool priority = read(bits, 1);
    const bool uniform = read(bits, 1);
    if (!uniform && !allow_spread_) return "unsupported MPEG-H nonuniform spread";
    // ooa_mpegh_block declares one width interpretation for all its updates.
    if (!groups_.empty() && uniform != uniform_spread_) return "unsupported mixed MPEG-H spread modes";
    padding(bits);
    uniform_spread_ = uniform;
    groups_.push_back({count_, object_count, step, priority});
    count_ += object_count;
    max_updates_ += object_count * (1024 / step);
    ramps_.reserve(max_updates_);
    authored_.reserve(max_updates_);
    return {};
} catch (std::string_view message) {
    return message;
}

void ObjectMetadata::decode(std::span<const std::optional<BitReader>> payloads, bool independent) {
    // Commit all groups together. A damaged late group must not advance an
    // earlier group's differential predictor or replace its reusable trajectory.
    auto next = history_;
    ramps_.clear();
    for (std::size_t i = 0; i < groups_.size(); ++i) {
        const auto& group = groups_[i];
        if (payloads[i])
            decode_group(*payloads[i], independent, group, next.flags[i],
                         std::span(next.values).subspan(group.first, group.count));
        else
            repeat(group);
    }
    if (groups_.size() > 1) {
        std::ranges::sort(ramps_, [](const auto& a, const auto& b) {
            return a.begin != b.begin ? a.begin < b.begin : a.signal < b.signal;
        });
    }
    authored_ = ramps_;
    next.initialized = true;
    history_ = next;
}

void ObjectMetadata::decode_group(BitReader bits, bool independent, const Group& group,
                                  Flags& flags, std::span<Codes> values) {
    // ISO/IEC 23008-3, object_metadata_low_delay. Intra frames group
    // values by field. Dynamic frames update selected objects one by one.
    unsigned begin = 0;
    const unsigned fields = uniform_spread_ ? spread + 1 : depth + 1;
    const auto shared = [&](bool& fixed) {
        fixed = group.count > 1 && read(bits, 1);
        return fixed || (group.count > 1 && read(bits, 1));
    };
    const auto update = [&] {
        if (read(bits, 1)) {
            for (unsigned f = 0; f < flags.fixed.size(); ++f) {
                const bool common = shared(flags.fixed[f]);
                // All spread components share one fixed/common decision.
                // Each object's entire tuple precedes the next object's width.
                const auto end = f == spread ? fields : f + 1;
                for (unsigned i = 0; i < group.count; ++i)
                    for (unsigned j = f; j < end; ++j)
                        values[i][j] = common && i ? values[0][j] : absolute_value(bits, j);
            }
            // ISO/IEC 23008-9 §§5.14.8–10. All objects are delivered.
            // Only the fixed flag affects later payload boundaries.
            if (group.priority) {
                const auto priorities = shared(flags.priority_fixed) ? 1u : group.count;
                if (!bits.skip(3 * priorities)) throw "truncated MPEG-H object priority"sv;
            }
            return;
        }
        if (independent || (!begin && !history_.initialized)) throw "invalid differential MPEG-H object entry"sv;
        const bool absolute = read(bits, 1);
        for (unsigned i = 0; i < group.count; ++i) {
            if (!read(bits, 1)) continue;
            // Fraunhofer and the Ittiam writer disagree on the order
            // and widths of absolute nonuniform spread with priority.
            if (absolute && group.priority && !uniform_spread_ && !flags.fixed[spread])
                throw "unsupported MPEG-H absolute nonuniform spread with priority"sv;
            auto& q = values[i];
            const auto width = absolute ? 0 : read(bits, 3) + 2;
            for (unsigned f = 0; f < fields; ++f) {
                if (flags.fixed[f < spread ? f : spread]) {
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
            if (group.priority && !flags.priority_fixed) {
                if (absolute) (void)read(bits, 3);
                else if (read(bits, 1)) (void)read(bits, std::min(width, 4u));
            }
        }
    };

    // A present subframe supplies its final target. Interpolate over
    // skipped interior slots and hold the last target through the tail.
    for (unsigned end = group.step; end <= 1024; end += group.step) {
        const bool present = group.step == 1024 || read(bits, 1);
        if (!present && end != 1024) continue;
        if (!present && !begin) throw "empty MPEG-H object frame"sv;
        if (present) update();
        for (unsigned i = 0; i < group.count; ++i) {
            const auto last = point(values[i], allow_spread_);
            const auto first = begin ? ramps_[ramps_.size() - group.count].last
                : history_.initialized ? point(history_.values[group.first + i], allow_spread_) : last;
            ramps_.push_back({first_signal_ + group.first + i, begin, end, first, last});
        }
        begin = end;
    }
    padding(bits);
}

// An absent or empty OAM on a dependent AU repeats the decoded target
// schedule, including skipped slots. Only its entry point changes. Keep
// the unadjusted targets so the current MAE offsets apply exactly once.
void ObjectMetadata::repeat(const Group& group) {
    if (!history_.initialized) throw "unsupported missing MPEG-H metadata element"sv;
    for (const auto& saved : authored_) {
        const auto index = saved.signal - first_signal_;
        if (index < group.first || index >= group.first + group.count) continue;
        auto& ramp = ramps_.emplace_back(saved);
        if (ramp.begin == 0) ramp.first = point(history_.values[index], allow_spread_);
    }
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
