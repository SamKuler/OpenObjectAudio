// SPDX-License-Identifier: Apache-2.0
#include "interaction.hpp"

#include <algorithm>
#include <bitset>
#include <cmath>
#include <limits>
#include <utility>

namespace ooa::mpegh {
namespace {
using Error = std::string_view;

bool contains(const MpeghSwitchGroup& sw, unsigned id) {
    return std::ranges::find(sw.members, id) != sw.members.end();
}

Error check_scene(unsigned level, unsigned signals, const MpeghScene& scene) {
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

    // Descriptions, content labels and the parsed preset extension do not
    // require an additional gain, position or loudness processing stage.
    for (const auto type : scene.data_types)
        if (type > 2 && type != 5 && type != 8) return "unsupported MPEG-H interaction data set";

    if (scene.element_offset || scene.max_element_id + 1 != signals)
        return "unsupported MPEG-H metadata element range";
    // The parser has checked global uniqueness of metadata element IDs.
    std::size_t assigned{};
    for (const auto& group : scene.groups) {
        assigned += group.members.size();
        for (const auto id : group.members)
            if (id >= signals) return "unsupported MPEG-H interaction signal ID";
    }
    if (assigned != signals) return "unsupported MPEG-H incomplete interaction signal coverage";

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
              unsigned first_object, std::size_t& matched, InteractionState& state) {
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

    const bool movable = group.allow_position &&
        std::ranges::all_of(group.members, [=](unsigned id) { return id >= first_object; });
    if (movable) {
        const unsigned q = group.position_limits;
        state.allow_position = true;
        state.minimum = {std::max(-180.f, -1.5f * (q >> 25)), std::max(-90.f, -3.f * ((q >> 13) & 31)),
                         distance_factor((q >> 4) & 15)};
        state.maximum = {std::min(180.f, 1.5f * ((q >> 18) & 127)), std::min(90.f, 3.f * ((q >> 8) & 31)),
                         distance_factor(q & 15)};
        if (state.minimum.distance_factor > state.maximum.distance_factor)
            return "invalid MPEG-H interaction distance limits";
    }
    std::optional<unsigned> authored;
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
        state.allow_position = c.on && !c.disable_position && movable;
        enabled = c.on;
        state.allow_on_off = false;
        state.allow_gain = c.on && !c.disable_gain && group.allow_gain;
        if (c.gain) state.gain_db = (static_cast<float>(*c.gain) - 191.f) * 0.5f;
        break; // The parser permits one condition per logical target.
    }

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
    // Resolve the member first. An offset targets the selected member,
    // never a speaker bed sharing the same switch.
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
    state.on = enabled && state.selected;
    return {};
}
} // namespace

std::string_view Interaction::configure(unsigned level, unsigned signals, unsigned bed_channels,
                                        const MpeghScene& scene, InteractionOptions options) {
    if (auto error = check_scene(level, signals, scene); !error.empty()) return error;
    Interaction next;
    next.scene_ = scene;
    next.gains_.resize(signals);
    next.downmix_id_ = options.downmix_id;
    if (options.positions) next.offsets_.resize(signals - bed_channels);
    std::optional<unsigned> initial;
    if (!scene.presets.empty()) initial = std::ranges::min_element(scene.presets, {}, &MpeghPreset::id)->id;
    if (auto error = next.select(initial, {}); !error.empty()) return error;
    *this = std::move(next);
    return {};
}

std::string_view Interaction::select(std::optional<unsigned> preset_id,
                                     std::span<const InteractionControl> overrides) {
    std::span<const MpeghCondition> conditions;
    if (preset_id) {
        const auto preset = std::ranges::find(scene_.presets, *preset_id, &MpeghPreset::id);
        if (preset == scene_.presets.end()) return "unknown MPEG-H preset ID";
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
    const auto first_object = static_cast<unsigned>(gains_.size() - offsets_.size());
    std::size_t matched{};
    for (const auto& group : scene_.groups) {
        const auto sw = std::ranges::find_if(scene_.switch_groups, [&](const auto& s) { return contains(s, group.id); });
        const auto* owner = sw == scene_.switch_groups.end() ? nullptr : &*sw;
        auto error = resolve(group, owner, conditions, overrides, first_object, matched, states.emplace_back());
        if (!error.empty()) return error;
    }
    if (matched != overrides.size()) return "unknown or repeated MPEG-H interaction target";

    // All controls have succeeded. The MAE IDs now index the restored
    // channel order, including shifted pairs and the optional object group.
    for (std::size_t i = 0; i < states.size(); ++i) {
        const float gain = states[i].on ? std::pow(10.f, states[i].gain_db / 20.f) : 0.f;
        for (const auto id : scene_.groups[i].members) {
            gains_[id] = gain;
            if (id >= first_object) offsets_[id - first_object] = states[i].position;
        }
    }
    states_ = std::move(states);
    preset_id_ = preset_id;
    return {};
}

void Interaction::apply(std::span<float> pcm) const noexcept {
    for (std::size_t channel = 0; channel < gains_.size(); ++channel) {
        const auto gain = gains_[channel];
        if (gain == 1.f) continue;
        for (auto i = channel; i < pcm.size(); i += gains_.size())
            pcm[i] = gain == 0.f ? 0.f : pcm[i] * gain;
    }
}

} // namespace ooa::mpegh
