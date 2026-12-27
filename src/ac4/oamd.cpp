// SPDX-License-Identifier: Apache-2.0
#include "oamd.hpp"
#include "fields.hpp"
#include "../oamd_anchors.hpp"
#include "../oamd_divergence.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <optional>

namespace ooa::ac4 {
namespace {
using namespace std::string_view_literals;

// TS 103 190-2 §§6.2.2.4 and 6.2.8. The same prefix codes carry
// dynamic object properties inside either OAMD or audio substreams.
struct Metadata {
    BitReader& bits;
    bool bind_zones{};
    bool bind_divergence{};
    bool bind_width{};
    bool bind_anchors{};

    unsigned read(unsigned width = 1) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated AC-4 OAMD field"sv;
        return static_cast<unsigned>(value);
    }

    unsigned prefix() { return read() ? 2 + read() : 0; } // 0, 10, 11

    void common_data(OamdGroup& group, std::string_view distribution_error) {
        if (!read()) (void)read(5); // TS 103 448 §5.1.5 ignores master_screen_size_ratio.
        const bool distribute = read();
        // Report the first unsupported tool before reading its successors.
        if (distribute && !distribution_error.empty()) throw distribution_error;
        group.distribute_bed_channels = distribute;
        if (read()) {
            group.control = read_common_extension(bits).control;
            if (group.control.mode == Ac4OamdControl::unsupported)
                throw "unsupported AC-4 OAMD common extension"sv;
        }
    }

    // §§6.2.3.4, 6.2.3.6. The byte budget includes ajoc_bed_info
    // (one or four bits) and skip_data, with no alignment before ajoc().
    // The count describes render information. Speaker IDs come from the TOC.
    void downmix_extension(unsigned objects) {
        unsigned bytes;
        if (!variable_bits(bits, 3, 1, bytes)) throw "invalid AC-4 A-JOC downmix extension size"sv;
        if (bytes > bits.remaining_bits() / 8) throw "truncated AC-4 A-JOC downmix extension"sv;
        const auto start = bits.position();
        if (read() && read(3) > objects) throw "invalid AC-4 A-JOC bed render count"sv;
        (void)bits.skip(static_cast<std::size_t>(bytes) * 8 - (bits.position() - start));
    }

    unsigned ramp() {
        constexpr unsigned fixed[]{0, 512, 1536};
        constexpr unsigned table[]{32, 64, 128, 256, 320, 480, 1000, 1001,
                                   1024, 1600, 1601, 1602, 1920, 2000, 2002, 2048};
        const auto code = read(2);
        if (code < 3) return fixed[code];
        return read() ? table[read(4)] : read(11);
    }

    OamdSchedule timing(unsigned samples, bool iframe_global) {
        OamdSchedule schedule;
        unsigned offset = 0;
        switch (prefix()) {
        case 2: offset = read() ? (read() ? 24 : 8) : 16; break;
        case 3: offset = read(5); break;
        }
        schedule.count = read(3);
        if (!schedule.count && iframe_global) throw "missing AC-4 OAMD I-frame update"sv;
        for (unsigned b = 0; b < schedule.count; ++b) {
            const auto sample = offset + 32 * read(6);
            if (sample >= samples || (b && sample <= schedule.times[b - 1].sample))
                throw "invalid AC-4 OAMD update time"sv;
            schedule.times[b] = {sample, ramp()};
        }
        return schedule;
    }

    OamdGroup group_header(unsigned samples, bool iframe_global, std::string_view distribution_error) {
        OamdGroup group;
        if (read()) common_data(group, distribution_error);
        if (read()) group.timing = timing(samples, iframe_global);
        return group;
    }

    void end_substream() const {
        if (bits.remaining_bits() >= 8) throw "unexpected bytes after AC-4 OAMD"sv;
    }

    // Tables 100–102. Gain inheritance points across objects in the
    // same block. Basic-info reuse instead points back in time.
    void basic(ObjectUpdate& u, const ObjectUpdate* neighbor) {
        u.gain = u.priority = 1;
        if (read()) return;
        const auto code = prefix();
        if (code != 3) {
            switch (prefix()) {
            case 0: {
                const auto value = read(6);
                const auto db = (value < 15 ? 15.0 : 14.0) - value;
                u.gain = std::pow(10.0, db / 20);
                break;
            }
            case 2: u.gain = 0; break;
            case 3:
                // Table 101 names the previous object. An intervening
                // A-JOC row has its own schedule and no group block.
                if (!u.signal_index) throw "AC-4 OAMD gain lacks preceding object"sv;
                if (!neighbor || neighbor->signal_index + 1 != u.signal_index)
                    throw "unsupported AC-4 OAMD gain across A-JOC rows"sv;
                u.gain = neighbor->gain;
                break;
            }
        }
        if (code) u.priority = read(5) / 31.0;
    }

    // §6.3.9.8.4. Refinements are at most 2/5 of a step, so the nearest
    // grid point is always the standard predictor, even at a clipped wall.
    int delta(double previous, int scale) {
        const auto code = static_cast<int>(read(3));
        const auto change = code < 4 ? code : code - 8;
        const auto base = static_cast<int>(std::round(previous * scale));
        return base + change;
    }

    struct Grid { double x, y, z; };

    // Tables 109–111. Mode 01 uses this object's previous update,
    // independently of position, zone and basic-info reuse.
    double divergence(double previous, bool no_delta) {
        const auto mode = read(2);
        if (mode == 0) return detail::oamd_divergence_table[read(2)];
        if (mode == 1) {
            if (no_delta) throw "AC-4 OAMD divergence lacks preceding update"sv;
            return previous;
        }
        const auto code = read(6); // §6.2.8.7 includes this field for mode 11.
        if (mode == 3 || !code) throw "unsupported AC-4 OAMD reserved divergence"sv;
        return detail::oamd_divergence_values[code - 1];
    }

    // Tables 105–108. A fresh group resets any omitted properties.
    void other_properties(ObjectUpdate& u, bool no_delta) {
        const auto mask = read() ? 0u : read(4);
        const auto supported = (bind_width ? 1u : 0u) | (bind_anchors ? 6u : 0u) | (bind_divergence ? 8u : 0u);
        if (mask & ~supported) throw "unsupported AC-4 OAMD additional rendering properties"sv;
        if (mask & 1) {
            if (read()) {
                for (auto& axis : u.width) axis = read(5) / 31.0;
            } else {
                u.width.fill(read(5) / 31.0);
            }
        } else {
            u.width = {};
        }
        if (mask & 2) {
            u.screen_factor = (read(3) + 1) / 8.0;
            u.depth_exponent = detail::oamd_depth_exponents[read(2)];
        } else {
            u.screen_factor = u.depth_exponent = 0;
        }
        if (mask & 4) {
            u.distance_factor = read() ? std::numeric_limits<double>::infinity()
                                       : detail::oamd_distance_factors[read(4)];
        } else {
            u.distance_factor = 0;
        }
        u.divergence = (mask & 8) ? divergence(u.divergence, no_delta) : 0;
    }

    std::optional<Grid> render(ObjectUpdate& u, bool no_delta) {
        // PART_REUSE sends other, zone, position in that order.
        unsigned mask = 7;
        if (!no_delta) {
            if (read()) mask = 0;
            else if (read()) mask = read(3);
        }
        std::optional<Grid> position;
        if (mask & 1) {
            auto& grid = position.emplace();
            if (!no_delta && read()) {
                grid.x = delta(u.x, 62);
                grid.y = delta(u.y, 62);
                grid.z = delta(u.z, 15);
            } else {
                grid.x = std::min(62U, read(6));
                grid.y = std::min(62U, read(6));
                const auto sign = read() ? 1.0 : -1.0;
                grid.z = sign * read(4);
            }
        }
        if (mask & 2) {
            // Tables 103–104. Flag [0] arrives first. A fresh group
            // starts with all zones and elevation enabled, snap off.
            const auto flags = read() ? 0 : read(3);
            u.zone_mask = (flags & 1) ? read(3) : 0;
            if (u.zone_mask == 7) throw "unsupported AC-4 OAMD reserved zone mask"sv;
            u.elevation = !(flags & 2);
            u.snap = (flags & 4) != 0;
        }
        if (!bind_zones && (u.zone_mask || !u.elevation || u.snap)) {
            if (!(mask & 2) && !u.active) throw "unsupported AC-4 OAMD reuse of inactive zone defaults"sv;
            throw "unsupported AC-4 OAMD zone constraints or snap"sv;
        }
        if (mask & 4) other_properties(u, no_delta);
        return position;
    }

    // §§6.2.8.5, 6.2.8.10–11. The byte-counted table can start between
    // bytes. Only active dynamic objects signal b_ext_prec_pos. When
    // absent or clear, no axis has a residual (§6.3.9.12.1).
    std::array<int, 3> additional_metadata(bool active_dynamic, bool position_updated, bool& trim_disabled) {
        const auto length = 8 * (1 + read(4));
        auto table = bits;
        if (!table.limit(length)) throw "truncated AC-4 OAMD object extension"sv;
        Metadata field{table};
        trim_disabled = field.read();
        const bool extended = active_dynamic && field.read();
        const auto mask = extended ? field.read(3) : 0;
        // §3.4 and tables 122–125. Flags arrive Z, Y, X (index 0
        // first), followed by the selected values in X, Y, Z order.
        constexpr int values[]{1, 2, -1, -2};
        std::array<int, 3> fifths{};
        for (unsigned axis = 0; axis < 3; ++axis)
            if (mask & (1U << axis)) fifths[axis] = values[field.read(2)];
        // Table 121 defines all four headphone modes. Neither the mode
        // nor the tracking flag changes the loudspeaker position or gain.
        if (field.read()) (void)field.read(3);
        if (mask && !position_updated) throw "unsupported AC-4 OAMD precision on reused position"sv;
        if (table.remaining_bits() >= 8 || field.read(static_cast<unsigned>(table.remaining_bits())))
            throw "unsupported AC-4 OAMD reserved object data"sv;
        (void)bits.skip(length);
        return fifths;
    }

    // Clamp after adding the signed refinement to the signed base.
    static double coordinate(double base, int fifths, double minimum, double scale) {
        if (!fifths) return std::clamp(base, minimum, scale) / scale;
        return std::clamp(base * 5 + fifths, minimum * 5, scale * 5) / (scale * 5);
    }

    void update(ObjectUpdate& u, bool no_delta, const ObjectUpdate* neighbor, bool dynamic) {
        std::optional<Grid> position;
        if (read()) {
            u.active = false;
            u.gain = u.priority = 0;
            u.x = u.y = 0.5;
            u.z = 0;
        } else {
            if (no_delta || !read()) basic(u, neighbor);
            if (dynamic) position = render(u, no_delta);
            u.active = true;
        }
        if (!u.active || !dynamic) {
            // §6.2.8.5 and table 99 DEFAULT also apply to LFE, beds and ISF.
            u.zone_mask = 0;
            u.elevation = u.snap = false;
            u.divergence = 0;
            u.width = {};
            u.screen_factor = u.depth_exponent = u.distance_factor = 0;
        }
        std::array<int, 3> fifths{};
        u.trim_disabled = false;
        if (read()) fifths = additional_metadata(dynamic && u.active, position.has_value(), u.trim_disabled);
        if (position) {
            u.x = coordinate(position->x, fifths[0], 0, 62);
            u.y = coordinate(position->y, fifths[1], 0, 62);
            u.z = coordinate(position->z, fifths[2], -15, 15);
        }
    }
};

OamdSchedule require_timing(const std::optional<OamdSchedule>& group) {
    if (!group) throw "unsupported AC-4 OAMD without group timing"sv;
    return *group;
}

struct Trim {
    double centre{}, surround{}, height{}, limit{};
    double listener{}, top_bottom{};
    bool has_top{};

    bool adjusts_gain() const { return centre || surround || height || limit; }

    // Part 2 §§6.3.9.10–11. Warp is global. The per-update exemption
    // disables both custom balance and trim. Use OOA room v1 at coded Z.
    double depth(const ObjectUpdate& u, bool warp) const {
        const double y = warp ? 2 * u.y : u.y;
        return u.trim_disabled ? y : detail::balanced_y(y, u.z, listener, top_bottom);
    }

    // TS 103 448 §§5.1–5.3. Screen mapping cancels snap and preserves
    // Y. Its X/Z values depend on the host's playback screen. Limiting
    // the default trim at Y >= .6 removes the Z dependency.
    bool needs_geometry(const ObjectUpdate& u, double y, const std::optional<TrimTarget>& target) const {
        if (target && target->screen) return false;
        if (u.snap && !u.screen_factor) return !target;
        if (!target && height && !u.elevation && u.z != 0) return true;
        if (!u.screen_factor || y >= 1) return false;
        if (centre && y < .15 && std::abs(u.z) < .15) return true;
        return (!target || has_top) && u.elevation && (height || (limit && y < .6));
    }

    double db(const ObjectUpdate& u, const std::optional<TrimTarget>& target) const {
        // TS 103 448 §§5.1.1–3. Map the screen before the zone reset.
        double x = u.x, y = u.y, z = u.z;
        if (u.screen_factor && target && target->screen)
            target->screen->scale(x, y, z, u.screen_factor, u.depth_exponent, has_top);
        if (has_top && !u.elevation) z = 0;
        if (u.snap && !u.screen_factor) {
            // TS 103 448 §§5.1.4, 5.3. Apply trim at the target of
            // OOA's actual-speaker snap, preserving the coded position.
            const auto grid = target->grid;
            const auto& p = grid[snap_channel(grid, u.zone_mask, u.elevation, 2 * x - 1, 1 - 2 * y, z)];
            x = (p.x + 1) / 2;
            y = (1 - p.y) / 2;
            z = p.z;
        }
        if (limit) return detail::default_trim_db(limit, y, z);
        const auto weights = detail::custom_trim_weights(x, y, z);
        return surround * weights.surround + height * weights.height + centre * weights.centre;
    }
};

Trim select_trim(const Ac4OamdControl& control, const std::optional<TrimTarget>& target) {
    if (!target) {
        // Without a playback layout all configurations must agree and
        // the stereo-only centre gain must be absent.
        const auto& first = control.configs.front();
        if (first.use_default || first.centre != Ac4Trim::absent ||
            !std::ranges::all_of(control.configs, [&](const Ac4Trim& cfg) { return cfg == first; }))
            throw "unsupported AC-4 OAMD trim requires an output layout"sv;
    }
    const auto& cfg = control.configs[target ? target->layout.config() : 0];
    const bool top = target && target->layout.top;
    // TS 103 448 §5.3.1. Omission selects the default algorithm. An
    // explicit disable or an empty custom entry instead has zero gain in dB.
    if (target && (control.mode == Ac4OamdControl::none || cfg.use_default))
        return {.limit = target->layout.default_limit_db(), .has_top = top};
    // Part 2 tables 116–118. Code 14 is -15 dB. Last entry is omission.
    constexpr double db[]{6, 3, 1.5, .75, -.75, -1.5, -3, -4.5, -6, -7.5, -9, -10.5, -12, -13.5, -15, -36, 0};
    return {.centre = target && !target->layout.mid ? db[cfg.centre] : 0,
            .surround = db[cfg.surround], .height = db[cfg.height],
            .listener = cfg.balance_listener / 16., .top_bottom = cfg.balance_top_bottom / 16., .has_top = top};
}
} // namespace

OamdGroup read_ajoc_group(BitReader& bits, unsigned frame_samples, bool iframe_global, bool reject_distribution) {
    return Metadata{bits}.group_header(frame_samples, iframe_global,
        reject_distribution ? "unsupported AC-4 A-JOC bed distribution"sv : ""sv);
}

std::vector<ObjectUpdate> OamdState::decode_group_objects(BitReader& bits, const OamdGroup& common,
                                                          const Ac4Group& group, std::span<const OamdSlot> slots) {
    // §6.2.8.4 skips A-JOC rows. Prediction follows the compact list
    // of direct objects, while slots and signal indices cover all rows.
    std::vector<unsigned> positions;
    unsigned base{};
    for (const auto& a : group.audio) {
        if (!a.ajoc)
            for (unsigned i = 0; i < a.object_count; ++i) positions.push_back(base + i);
        base += a.object_count;
    }
    if (positions.empty()) {
        Metadata{bits}.end_substream();
        return {};
    }
    return decode_blocks(bits, static_cast<unsigned>(positions.size()), group.oamd_independent,
                         require_timing(common.timing), Source::separate, common.control, std::nullopt, 0,
                         slots, positions);
}

std::vector<ObjectUpdate> OamdState::decode(std::span<const std::uint8_t> data, unsigned objects,
                                            bool independent, unsigned frame_samples, bool iframe_global,
                                            std::optional<unsigned> lfe, std::span<const OamdSlot> slots,
                                            bool bind_bed, bool* distribute_bed_channels) {
    BitReader bits(data);
    const auto group = Metadata{bits}.group_header(frame_samples, iframe_global,
        bind_bed && !distribute_bed_channels ? "unsupported AC-4 direct bed distribution"sv : ""sv);
    // §§6.2.1.11, 6.2.8.4. Keep coded object order, including a bed's
    // LFE in table order, until gain prediction is complete.
    auto updates = decode_blocks(bits, objects, independent, require_timing(group.timing), Source::separate,
                                 group.control, lfe, 0, slots);
    if (distribute_bed_channels)
        *distribute_bed_channels = bind_bed && group.distribute_bed_channels.value_or(false);
    return updates;
}

std::vector<ObjectUpdate> OamdState::decode_downmix(BitReader& bits, unsigned objects, bool independent,
                                                    unsigned frame_samples, bool iframe_global, unsigned first_dynamic,
                                                    OamdSchedule& schedule,
                                                    const std::optional<OamdSchedule>& group, Ac4OamdControl control) {
    Metadata md{bits};
    schedule = md.read() ? md.timing(frame_samples, iframe_global) : require_timing(group);
    return decode_blocks(bits, objects, independent, schedule, Source::downmix, control, std::nullopt, first_dynamic);
}

std::vector<ObjectUpdate> OamdState::decode_upmix(BitReader& bits, unsigned objects, bool independent,
                                                  unsigned frame_samples, bool iframe_global, unsigned first_dynamic,
                                                  const OamdSchedule* downmix,
                                                  const std::optional<OamdSchedule>& group, Ac4OamdControl control) {
    // §6.2.3.4. When b_umx_timing is clear the derive bit is present
    // even for a static downmix, which has no Core object schedule.
    Metadata md{bits};
    OamdSchedule schedule;
    if (md.read()) schedule = md.timing(frame_samples, iframe_global);
    else if (md.read()) {
        if (!downmix) throw "AC-4 OAMD timing references absent downmix"sv;
        schedule = *downmix;
    } else schedule = require_timing(group);
    return decode_blocks(bits, objects, independent, schedule, Source::upmix, control, std::nullopt, first_dynamic);
}

std::vector<ObjectUpdate> OamdState::decode_blocks(BitReader& bits, unsigned objects, bool independent,
                                                   const OamdSchedule& schedule, Source source,
                                                   Ac4OamdControl control, std::optional<unsigned> lfe, unsigned first_dynamic,
                                                   std::span<const OamdSlot> slots,
                                                   std::span<const unsigned> positions) {
    Metadata md{bits, bind_zones_, bind_divergence_, bind_width_, bind_anchors_};
    const auto& times = schedule.times;
    const auto blocks = schedule.count;
    if ((!blocks || !independent) && previous_.size() != objects)
        throw "expected independent AC-4 OAMD start"sv;

    // §§6.2.8.3–4. For dynamic objects with one data set both syntaxes
    // are object-major. Deliver all signals at each instant together.
    std::vector<ObjectUpdate> result(blocks * objects);
    const bool warp_y = control.mode == Ac4OamdControl::warp_y;
    const auto trim = select_trim(control, trim_target_);
    // Direct groups can interleave static and dynamic substreams.
    // A-JOC instead has a single static prefix in each portion.
    const auto is_dynamic = [&](unsigned i) {
        return slots.empty() ? i >= first_dynamic && i != lfe
                             : std::holds_alternative<OamdDynamicSlot>(slots[i]);
    };
    for (unsigned i = 0; i < objects; ++i) {
        auto state = independent ? ObjectUpdate{} : previous_[i];
        state.signal_index = positions.empty() ? i : positions[i];
        const bool dynamic = is_dynamic(state.signal_index);
        for (unsigned b = 0; b < blocks; ++b) {
            const auto index = b * objects + i;
            // Part 2 §§6.2.8.3–5. A non-dynamic signal can still provide
            // the gain predictor for a following dynamic object.
            md.update(state, independent && !b, i ? &result[index - 1] : nullptr, dynamic);
            // Part 2 table 113 specifies doubling. TS 103 448 table 2
            // bounds the renderer input to [0,1] without a clipping rule.
            if (warp_y && dynamic && state.active && state.y > .5)
                throw "unsupported AC-4 OAMD warp beyond the rear wall"sv;
            if (trim.adjusts_gain() && dynamic && state.active && state.gain && !state.trim_disabled &&
                trim.needs_geometry(state, trim.depth(state, warp_y), trim_target_))
                throw "unsupported AC-4 OAMD trim requires playback coordinates"sv;
            state.sample_offset = times[b].sample;
            state.ramp_samples = times[b].ramp;
            result[index] = state;
        }
    }
    if (source == Source::separate) md.end_substream();
    if (source == Source::downmix && md.read()) md.downmix_extension(objects);
    if (blocks) previous_.assign(result.end() - objects, result.end());
    // Save raw predictors before adjusting any position or gain. Gain
    // inheritance from a neighbouring signal also uses its coded level.
    if (warp_y || trim.listener || trim.top_bottom || trim.adjusts_gain()) {
        for (auto& u : result) {
            if (!u.active || !is_dynamic(u.signal_index)) continue;
            u.y = trim.depth(u, warp_y);
            if (trim.adjusts_gain() && u.gain && !u.trim_disabled)
                u.gain *= std::pow(10., trim.db(u, trim_target_) / 20.);
        }
    }
    return result;
}
} // namespace ooa::ac4
