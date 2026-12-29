// SPDX-License-Identifier: Apache-2.0
#include "interaction.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <limits>
#include <utility>

namespace ooa::mpegh {

// ISO/IEC 23008-9 §6.3. A packet describes every group by ID, including
// inactive switch members. Host controls instead address the switch itself.
struct UserInteraction {
    struct Group {
        bool on{};
        std::optional<unsigned> position{}, gain{};
    };
    std::array<Group, 128> groups{};
    std::array<std::optional<unsigned>, 32> members{};
};

namespace {
using Error = std::string_view;

bool contains(const MpeghSwitchGroup& sw, unsigned id) {
    return std::ranges::find(sw.members, id) != sw.members.end();
}

Error check_scene(unsigned level, unsigned elements, const MpeghScene& scene) {
    // ISO/IEC 23008-9:2023 Tables 12-15. The FD decoder checks the active signal limit.
    constexpr unsigned group_limits[]{5, 9, 16, 28};
    constexpr unsigned switch_limits[]{2, 4, 8, 14};
    constexpr unsigned preset_limits[]{4, 4, 8, 16};
    constexpr unsigned condition_limits[]{5, 9, 16, 16};
    const auto index = level - 1;
    if (scene.groups.size() > group_limits[index] || scene.switch_groups.size() > switch_limits[index] ||
        scene.presets.size() > preset_limits[index])
        return "unsupported MPEG-H interaction directory size";
    for (const auto& preset : scene.presets)
        if (preset.conditions.size() > condition_limits[index] || preset.downmixes.size() > preset_limits[index])
            return "unsupported MPEG-H preset size";

    // Descriptions, content labels, preset extensions and loudness compensation.
    for (const auto type : scene.data_types)
        if (type > 2 && type != 5 && type != 8 && type != 9) return "unsupported MPEG-H interaction data set";

    if (scene.element_offset || scene.max_element_id + 1 != elements)
        return "unsupported MPEG-H metadata element range";
    // The parser has checked global uniqueness of metadata element IDs.
    std::size_t assigned{};
    for (const auto& group : scene.groups) {
        assigned += group.members.size();
        for (const auto id : group.members)
            if (id >= elements) return "unsupported MPEG-H interaction signal ID";
    }
    if (assigned != elements) return "unsupported MPEG-H incomplete interaction signal coverage";

    std::bitset<128> switched;
    for (const auto& sw : scene.switch_groups) {
        for (const auto id : sw.members) {
            if (switched[id]) return "unsupported MPEG-H group in multiple switches";
            switched.set(id);
        }
    }
    return {};
}

float distance_factor(unsigned code) {
    return std::max(0.00025f, std::ldexp(1.f, static_cast<int>(code) - 12));
}

PositionOffset preset_offset(unsigned code) {
    // The OOA playback profile follows the MPEG-H decoder's 128/32
    // neutral offsets. Inspection keeps all 18 bits unchanged.
    return {std::clamp((static_cast<int>(code >> 10) - 128) * 1.5f, -180.f, 180.f),
            std::clamp((static_cast<int>((code >> 4) & 63) - 32) * 3.f, -90.f, 90.f),
            distance_factor(code & 15)};
}

Error resolve(const MpeghGroup& group, const MpeghSwitchGroup* sw,
              std::span<const MpeghCondition> conditions, std::span<const InteractionControl> controls,
              const UserInteraction* packet, bool movable, std::size_t& matched, InteractionState& state,
              std::optional<float>& reference_db) {
    unsigned selected = sw ? sw->default_group : group.id;
    bool enabled = sw ? sw->default_on : group.default_on;
    state.allow_on_off = sw ? sw->allow_on_off : group.allow_on_off;
    state.allow_member = sw && sw->members.size() > 1;
    state.allow_gain = group.allow_gain;
    if (sw) state.switch_id = sw->id;
    if (group.allow_gain) {
        const auto minimum = group.gain_limits >> 5;
        state.min_gain_db = minimum ? static_cast<float>(minimum) - 63.f : -std::numeric_limits<float>::infinity();
        state.max_gain_db = static_cast<float>(group.gain_limits & 31u);
    }

    if (movable) {
        const unsigned q = group.position_limits;
        state.minimum = {std::max(-180.f, -1.5f * (q >> 25)), std::max(-90.f, -3.f * ((q >> 13) & 31)),
                         distance_factor((q >> 4) & 15)};
        state.maximum = {std::min(180.f, 1.5f * ((q >> 18) & 127)), std::min(90.f, 3.f * ((q >> 8) & 31)),
                         distance_factor(q & 15)};
        if (state.minimum.distance_factor > state.maximum.distance_factor)
            return "invalid MPEG-H interaction distance limits";
    }
    std::optional<unsigned> authored;
    bool position_enabled = group.allow_position;
    // A switch condition leaves the choice of member open. A condition
    // naming a member selects that member exclusively and fixes the choice.
    for (const auto& c : conditions) {
        if (c.switch_group) {
            if (!sw || sw->id != c.reference_id) continue;
        } else if (sw) {
            if (!contains(*sw, c.reference_id)) continue;
            if (!c.on) return "unsupported MPEG-H preset disabling a switch member";
            selected = c.reference_id;
            state.allow_member = false;
        } else if (group.id != c.reference_id) {
            continue;
        }
        authored = c.position;
        position_enabled = c.on && !c.disable_position && group.allow_position;
        enabled = c.on;
        state.allow_on_off = false;
        state.allow_gain = c.on && !c.disable_gain && group.allow_gain;
        if (c.gain) state.gain_db = (static_cast<float>(*c.gain) - 191.f) * 0.5f;
        break; // The parser permits one condition per logical target.
    }
    state.allow_position = position_enabled && movable;
    // The reference mix uses the selected preset before any host or packet
    // overrides, including the preset's choice of active switch member.
    if (enabled && selected == group.id) reference_db = state.gain_db;

    const auto control = std::ranges::find_if(controls, [&](const auto& input) {
        return input.switch_group == (sw != nullptr) && input.id == (sw ? sw->id : group.id);
    });
    if (control != controls.end()) {
        if (!sw || group.id == sw->default_group) ++matched;
        if (!control->on && !control->member && !control->gain_db && !control->position)
            return "empty MPEG-H interaction control";
        if (control->on) {
            if (!state.allow_on_off) return "MPEG-H group on/off locked";
            enabled = *control->on;
        }
        if (control->member) {
            if (!state.allow_member || !contains(*sw, *control->member)) return "invalid MPEG-H member selection";
            selected = *control->member;
        }
        if (control->gain_db) {
            if (!state.allow_gain) return "MPEG-H group gain locked";
            const auto gain = *control->gain_db;
            if (!std::isfinite(gain) || gain < state.min_gain_db || gain > state.max_gain_db)
                return "MPEG-H group gain outside interaction range";
            state.gain_db = gain;
        }
    }
    if (packet) {
        if (sw) {
            const auto active = packet->members[sw->id];
            if (state.allow_member && active) selected = *active;
            if (state.allow_on_off) enabled = active.has_value();
        } else if (state.allow_on_off) {
            enabled = packet->groups[group.id].on;
        }
        // A complete status can carry fields even for locked attributes.
        // Preset locks take precedence. The wire gain has a dedicated
        // mute code when the group permits an unbounded cut.
        const auto gain = packet->groups[selected].gain;
        if (state.allow_gain && gain) {
            if (!*gain && std::isinf(state.min_gain_db)) enabled = false;
            else state.gain_db = std::clamp(static_cast<float>(*gain) - 64.f, state.min_gain_db, state.max_gain_db);
        }
    }
    // Resolve the member first. An offset targets the selected member,
    // which can be an object group sharing a switch with a bed or field.
    state.selected = selected == group.id;
    if (state.selected && authored) {
        if (!movable) return "unsupported MPEG-H preset position";
        state.position = preset_offset(*authored);
    }
    if (state.selected && control != controls.end() && control->position) {
        if (!state.allow_position) return "MPEG-H group position locked";
        const auto& p = *control->position;
        const auto& lo = state.minimum;
        const auto& hi = state.maximum;
        if (!(p.azimuth >= lo.azimuth && p.azimuth <= hi.azimuth &&
              p.elevation >= lo.elevation && p.elevation <= hi.elevation &&
              p.distance_factor >= lo.distance_factor && p.distance_factor <= hi.distance_factor))
            return "MPEG-H position outside interaction range";
        state.position = p;
    }
    if (packet && state.selected && position_enabled && packet->groups[selected].position) {
        const auto p = preset_offset(*packet->groups[selected].position);
        if (state.allow_position) {
            state.position = {std::clamp(p.azimuth, state.minimum.azimuth, state.maximum.azimuth),
                              std::clamp(p.elevation, state.minimum.elevation, state.maximum.elevation),
                              std::clamp(p.distance_factor, state.minimum.distance_factor, state.maximum.distance_factor)};
        } else if (p.azimuth || p.elevation || p.distance_factor != 1.f) {
            return "unsupported MPEG-H user position";
        }
    }
    state.on = enabled && state.selected;
    return {};
}
} // namespace

std::string_view Interaction::configure(unsigned level, unsigned bed_channels, unsigned objects,
                                        unsigned hoa_channels, const MpeghScene& scene, InteractionOptions options) {
    const unsigned prefix = bed_channels + objects;
    if (auto error = check_scene(level, prefix + (hoa_channels != 0), scene); !error.empty()) return error;
    Interaction next;
    next.scene_ = scene;
    next.first_hoa_ = prefix;
    next.gains_.resize(prefix + hoa_channels);
    next.downmix_id_ = options.downmix_id;
    if (options.positions) next.offsets_.resize(objects);
    if (auto error = next.select(next.initial_preset_id(), {}); !error.empty()) return error;
    *this = std::move(next);
    return {};
}

std::optional<unsigned> Interaction::initial_preset_id() const noexcept {
    if (scene_.presets.empty()) return {};
    return std::ranges::min_element(scene_.presets, {}, &MpeghPreset::id)->id;
}

std::string_view Interaction::receive(const MhasPacket& source) try {
    BitReader bits(source.payload);
    constexpr Error truncated = "truncated MPEG-H user interaction";
    const auto read = [&](unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw truncated;
        return static_cast<unsigned>(value);
    };
    const auto padding = [&]() -> Error {
        if (bits.remaining_bits() >= 8 || read(static_cast<unsigned>(bits.remaining_bits())))
            return "invalid MPEG-H user interaction padding";
        return {};
    };
    if (source.type == 13) {
        // The UI manager can accompany a group update with uniDrcInterface.
        // Only disabled processing or empty effect lists retain the decoder
        // defaults. This profile has no encoded DRC sets.
        constexpr Error unsupported = "unsupported MPEG-H loudness or DRC request";
        if (read(1)) {
            read(8); // Signature type.
            if (!bits.skip(8 * read(8))) return truncated;
        }
        if (read(1)) return unsupported; // System layout request.
        if (read(1) && read(1)) return unsupported; // Loudness normalization on.
        if (read(1)) return unsupported; // Loudness parameters.
        if (read(1) && read(1)) {
            const auto requests = read(3);
            for (unsigned i = 0; i < requests; ++i) {
                if (read(2) != 0 || read(4) != 0) return unsupported;
                read(4); // Desired count has no effect on an empty list.
            }
        }
        if (read(1) || read(1)) return unsupported; // DRC parameters or extensions.
        return padding();
    }
    const auto signature_bytes = read(8);
    if (signature_bytes && !bits.skip(8 + 8 * signature_bytes)) return truncated;
    const bool uses_preset = read(1);
    const bool has_presets = !scene_.presets.empty();
    const auto count = read(7);
    if (uses_preset != has_presets || count != scene_.groups.size())
        return "invalid MPEG-H user interaction directory";
    std::optional<unsigned> preset;
    if (uses_preset) preset = read(5);
    UserInteraction packet;
    std::bitset<128> seen;
    for (unsigned i = 0; i < count; ++i) {
        const auto id = read(7);
        if (seen[id]) return "duplicate MPEG-H user group";
        seen.set(id);
        auto& group = packet.groups[id];
        group.on = read(1);
        if (read(1)) {
            if (!bits.skip(16)) return truncated;
            return "unsupported MPEG-H user WIRE routing";
        }
        if (group.on) {
            if (read(1)) group.position = read(18);
            if (read(1)) group.gain = read(7);
        }
    }
    if (read(1)) {
        if (!bits.skip(39)) return truncated;
        return "unsupported MPEG-H local zoom area";
    }
    if (const auto error = padding(); !error.empty()) return error;
    for (const auto& group : scene_.groups) {
        if (!seen[group.id]) return "missing MPEG-H user group";
        const auto& value = packet.groups[group.id];
        if (value.on && ((group.allow_position && !value.position) || (group.allow_gain && !value.gain)))
            return "incomplete MPEG-H user group";
    }
    for (const auto& sw : scene_.switch_groups) {
        auto& selected = packet.members[sw.id];
        for (const auto id : sw.members) {
            if (!packet.groups[id].on) continue;
            if (selected) return "multiple active MPEG-H switch members";
            selected = id;
        }
    }
    return apply(preset, {}, &packet);
} catch (Error error) {
    return error;
}

std::string_view Interaction::select(std::optional<unsigned> preset_id,
                                     std::span<const InteractionControl> overrides) {
    return apply(preset_id, overrides, nullptr);
}

std::string_view Interaction::apply(std::optional<unsigned> preset_id,
                                    std::span<const InteractionControl> overrides, const UserInteraction* packet) {
    std::span<const MpeghCondition> conditions;
    const auto& compensation = scene_.compensation;
    const auto* params = compensation ? &compensation->defaults : nullptr;
    if (preset_id) {
        const auto preset = std::ranges::find(scene_.presets, *preset_id, &MpeghPreset::id);
        if (preset == scene_.presets.end()) return "unknown MPEG-H preset ID";
        if (compensation) params = &compensation->presets[preset - scene_.presets.begin()];
        conditions = preset->conditions;
        if (!preset->downmixes.empty()) {
            if (!downmix_id_) return "unsupported MPEG-H downmix-specific preset";
            bool matched = false;
            for (const auto& mix : preset->downmixes) {
                if (mix.id != *downmix_id_) continue;
                if (matched) return "unsupported ambiguous MPEG-H downmix ID";
                conditions = mix.conditions;
                matched = true;
            }
        }
    }
    std::vector<InteractionState> states;
    states.reserve(scene_.groups.size());
    const auto first_object = first_hoa_ - offsets_.size();
    const auto object = [&](unsigned id) { return id >= first_object && id < first_hoa_; };
    std::size_t matched{};
    double reference_power{}, selected_power{};
    for (const auto& group : scene_.groups) {
        const auto sw = std::ranges::find_if(scene_.switch_groups, [&](const auto& s) { return contains(s, group.id); });
        const auto* owner = sw == scene_.switch_groups.end() ? nullptr : &*sw;
        const bool movable = group.allow_position && std::ranges::any_of(group.members, object);
        const auto index = states.size();
        auto& state = states.emplace_back();
        std::optional<float> reference_db;
        auto error = resolve(group, owner, conditions, overrides, packet, movable, matched, state, reference_db);
        if (!error.empty()) return error;
        // Dataset 9 measures each included group once, regardless of how
        // many speaker feeds, objects or HOA coefficients share its gain.
        if (params && (params->included.empty() || params->included[index])) {
            const auto& levels = compensation->group_loudness;
            const double level = levels.empty() ? 0.0 : 0.25 * levels[index] - 57.75;
            if (reference_db) reference_power += std::pow(10.0, (level + *reference_db) / 10.0);
            if (state.on) {
                // A finite host cut may underflow. Keep an active mix
                // distinct from mute so the boost limit still applies.
                const double power = std::pow(10.0, (level + state.gain_db) / 10.0);
                selected_power += std::max(power, std::numeric_limits<double>::min());
            }
        }
    }
    if (matched != overrides.size()) return "unknown or repeated MPEG-H interaction target";

    float compensation_db{};
    if (params && reference_power > 0 && selected_power > 0) {
        const double lower = params->min_gain == 15 ? -std::numeric_limits<double>::infinity()
                                                    : -3.0 * params->min_gain;
        const double db = 10.0 * (std::log10(reference_power) - std::log10(selected_power));
        compensation_db = static_cast<float>(std::clamp(db, lower, 3.0 * params->max_gain));
    }

    // Each bed or object ID selects one restored slot. The terminal
    // sound field has a single ID covering all reconstructed components.
    for (std::size_t i = 0; i < states.size(); ++i) {
        const float gain = states[i].on ? std::pow(10.f, (states[i].gain_db + compensation_db) / 20.f) : 0.f;
        for (const auto id : scene_.groups[i].members) {
            if (id == first_hoa_) std::fill(gains_.begin() + id, gains_.end(), gain);
            else gains_[id] = gain;
            // Mixed groups move only their OAM-bound members.
            if (object(id)) offsets_[id - first_object] = states[i].position;
        }
    }
    states_ = std::move(states);
    preset_id_ = preset_id;
    return {};
}

} // namespace ooa::mpegh
