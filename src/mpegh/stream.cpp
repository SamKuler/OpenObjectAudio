// SPDX-License-Identifier: Apache-2.0
#include <ooa/mpegh_stream.hpp>

#include "fields.hpp"
#include "prefix.hpp"

#include <algorithm>
#include <bit>
#include <bitset>
#include <utility>

namespace ooa {
namespace {
using mpegh::escaped_value;
using Error = std::string_view;

// A coded stream owns a group of sixteen configuration labels. Bare
// samples have no MHAS label and use a separate group.
constexpr std::uint64_t stream_group(std::uint64_t label) {
    return label ? 1 + (label - 1) / 16 : 0;
}

// ISO/IEC 23003-3 Table 67. Index 31 carries a 24-bit frequency instead.
constexpr std::array<unsigned, 31> rates{
    96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050,
    16000, 12000, 11025, 8000, 7350, 0, 0, 57600,
    51200, 40000, 38400, 34150, 28800, 25600, 20000, 19200,
    17075, 14400, 12800, 9600, 0, 0, 0
};

// ISO/IEC 23091-3 §6.2, including LFE signals. Index 8 (dual mono)
// does not identify a loudspeaker layout for this inspection path.
constexpr std::array<unsigned, 21> layout_sizes{
    0, 1, 2, 3, 4, 5, 6, 8, 0, 3, 4, 7, 8, 24, 8, 12, 10, 12, 14, 12, 14
};

bool read(BitReader& bits, unsigned width, unsigned& value) noexcept {
    std::uint64_t field;
    if (!bits.read(width, field)) return false;
    value = static_cast<unsigned>(field);
    return true;
}

bool flag(BitReader& bits, bool& value) noexcept {
    std::uint64_t field;
    if (!bits.read(1, field)) return false;
    value = field != 0;
    return true;
}

bool speaker_index(BitReader& bits, unsigned& index) noexcept {
    return read(bits, 7, index) && index <= 42 && index != 11 && index != 12;
}

Error flexible_layout(BitReader& bits, MpeghLayout& layout) {
    bool precise;
    if (!flag(bits, precise)) return "truncated MPEG-H angular precision";
    const auto angle = [&](bool elevation, int& degrees) {
        unsigned magnitude;
        if (!read(bits, (precise ? 8 : 6) - unsigned(elevation), magnitude)) return false;
        degrees = static_cast<int>(magnitude) * (precise ? 1 : 5);
        if (degrees > (elevation ? 90 : 180)) return false;
        if (degrees != 0 && degrees != 180) {
            bool negative;
            if (!flag(bits, negative)) return false;
            if (negative) degrees = -degrees;
        }
        return true;
    };
    for (unsigned i = 0; i < layout.speaker_count; ++i) {
        MpeghPosition position;
        bool indexed, on_axis;
        if (!flag(bits, indexed)) return "truncated MPEG-H speaker description";
        if (indexed) {
            unsigned index;
            if (!speaker_index(bits, index)) return "invalid MPEG-H CICP speaker";
            position.cicp = index;
            // The reflection flag is omitted on the median plane (0 or 180 degrees).
            on_axis = index == 2 || index == 3 || index == 10 || index == 19 ||
                      index == 22 || index == 25 || index == 29;
        } else {
            unsigned layer;
            if (!read(bits, 2, layer)) return "truncated MPEG-H elevation class";
            if (layer == 1) position.elevation = 35;
            if (layer == 2) position.elevation = -15;
            if ((layer == 3 && !angle(true, position.elevation)) ||
                !angle(false, position.azimuth) || !flag(bits, position.lfe))
                return "invalid MPEG-H speaker geometry";
            on_axis = position.azimuth == 0 || position.azimuth == 180;
        }
        if (!on_axis && !flag(bits, position.symmetric)) return "truncated MPEG-H speaker pair";
        if (position.symmetric && ++i == layout.speaker_count) return "MPEG-H speaker pair exceeds layout";
        layout.positions.push_back(position);
    }
    return {};
}

Error read_layout(BitReader& bits, MpeghLayout& layout) {
    if (!read(bits, 2, layout.type)) return "truncated MPEG-H layout";
    if (layout.type == 0) {
        unsigned index;
        if (!read(bits, 6, index)) return "truncated MPEG-H CICP layout";
        if (index >= layout_sizes.size() || !layout_sizes[index]) return "unsupported MPEG-H CICP layout";
        layout.cicp = index;
        layout.speaker_count = layout_sizes[index];
        return {};
    }
    std::uint64_t count;
    if (!escaped_value(bits, {5, 8, 16}, count)) return "truncated MPEG-H speaker count";
    layout.speaker_count = static_cast<unsigned>(count) + 1;
    if (layout.type == 2) return flexible_layout(bits, layout);
    if (layout.type == 1) {
        for (unsigned i = 0; i < layout.speaker_count; ++i) {
            unsigned index;
            if (!speaker_index(bits, index)) return "invalid MPEG-H CICP speaker";
            layout.speakers.push_back(index);
        }
    }
    return {};
}

// ISO/IEC 23008-3:2019/Amd.1 Table 14. HOA and SAOC counts are
// transport signals, before any coefficient or object reconstruction.
Error read_groups(BitReader& bits, MpeghConfig& config, unsigned& signals) {
    const auto& reference = config.reference_layout;
    unsigned count;
    if (!read(bits, 5, count)) return "truncated MPEG-H signal group count";
    for (unsigned i = 0; i <= count; ++i) {
        MpeghSignalGroup group;
        std::uint64_t size;
        if (!read(bits, 3, group.type) || !escaped_value(bits, {5, 8, 16}, size))
            return "truncated MPEG-H signal group";
        if (group.type > 3) return "unsupported MPEG-H signal group type";
        if (i && group.type < config.groups.back().type) return "invalid MPEG-H signal group order";
        group.signals = static_cast<unsigned>(size) + 1;
        signals += group.signals;
        if (group.type == 0 || group.type == 2) {
            bool present;
            if (!flag(bits, present)) return "truncated MPEG-H group layout flag";
            if (present) {
                if (const auto error = read_layout(bits, group.layout.emplace()); !error.empty()) return error;
            }
        }
        if (reference.type == 3 && (count || group.type || group.layout))
            return "invalid MPEG-H contribution layout";
        if (group.type == 0) {
            const auto& layout = group.layout ? *group.layout : reference;
            if (layout.speaker_count != group.signals) return "MPEG-H channel count disagrees with layout";
        }
        config.groups.push_back(std::move(group));
    }
    return {};
}

bool skip_sbr(BitReader& bits) noexcept {
    bool extra1, extra2;
    return bits.skip(3 + 4 + 4) && flag(bits, extra1) && flag(bits, extra2) &&
           (!extra1 || bits.skip(5)) && (!extra2 || bits.skip(6));
}

bool skip_mps212(BitReader& bits, unsigned stereo) noexcept {
    unsigned temporal_shape;
    bool phase_bands;
    return bits.skip(6) && read(bits, 2, temporal_shape) && bits.skip(4) && flag(bits, phase_bands) &&
           (!phase_bands || bits.skip(5)) && (stereo == 1 || bits.skip(6)) &&
           (temporal_shape != 2 || bits.skip(1));
}

Error channel_config(BitReader& bits, bool sbr, unsigned signals, unsigned free_in_group,
                     MpeghChannelElement& element) noexcept {
    const bool pair = element.type == MpeghChannelElement::Type::pair;
    bool enhanced;
    unsigned tools;
    if (!read(bits, 3, tools) || !flag(bits, enhanced) || (enhanced && !bits.skip(13 + unsigned(pair))))
        return "truncated MPEG-H core config";
    if (sbr && !skip_sbr(bits)) return "truncated MPEG-H SBR config";
    element.plain = !tools && !enhanced && !sbr;
    element.full_band_lpd_only = tools == 2 && !enhanced && !sbr;
    if (!pair) return {};
    if (sbr) {
        unsigned stereo;
        if (!read(bits, 2, stereo) || (stereo && !skip_mps212(bits, stereo)))
            return "truncated MPEG-H stereo config";
    }
    unsigned qce;
    bool shift;
    if (!read(bits, 2, qce)) return "truncated MPEG-H channel pair";
    if (qce) return "unsupported MPEG-H quad channel element";
    if (!flag(bits, shift)) return "truncated MPEG-H channel shift";
    if (shift) {
        // The field width uses the stream total. The second channel skips
        // shiftChannel1 + 1 free slots after placing the first in this group.
        unsigned distance;
        if (!read(bits, static_cast<unsigned>(std::bit_width(signals - 1)), distance) ||
            distance + 3 > free_in_group)
            return "invalid MPEG-H shifted channel";
        element.shift = distance + 1;
    }
    bool lpd{};
    if (!sbr && !flag(bits, lpd)) return "truncated MPEG-H LPD stereo flag";
    element.plain &= !lpd;
    element.full_band_lpd_only &= !lpd;
    return {};
}

Error read_elements(BitReader& bits, MpeghConfig& config, unsigned signals) {
    std::uint64_t count;
    if (!escaped_value(bits, {4, 8, 16}, count) || !flag(bits, config.element_lengths))
        return "truncated MPEG-H decoder configuration";
    config.elements = static_cast<unsigned>(count) + 1;
    unsigned covered{}, group{}, group_end = config.groups.front().signals;
    for (unsigned i = 0; i < config.elements; ++i) {
        unsigned type;
        if (!read(bits, 2, type)) return "truncated MPEG-H element type";
        if (type == 3) {
            std::uint64_t id, bytes, default_length{};
            bool has_default, fragmented;
            if (!escaped_value(bits, {4, 8, 16}, id) || !escaped_value(bits, {4, 8, 16}, bytes) ||
                !flag(bits, has_default) || (has_default && !escaped_value(bits, {8, 16, 0}, default_length)) ||
                !flag(bits, fragmented) || !bits.skip(8 * static_cast<std::size_t>(bytes)))
                return "truncated MPEG-H extension element";
            // ISO/IEC 23008-9:2023 Table 3. FILL and AudioPreRoll have
            // neither configuration bytes nor fragmented payloads.
            if (id == 0 && (bytes || fragmented))
                return "invalid MPEG-H fill declaration";
            if (id == 3 && (i || bytes || has_default || fragmented))
                return "invalid MPEG-H AudioPreRoll declaration";
            if (id == 0 || id == 5 || id == 7) {
                auto& metadata = id == 0 ? config.fill_elements : id == 5 ? config.object_metadata : config.hoa_metadata;
                const auto length = static_cast<std::size_t>(bytes);
                metadata.push_back({bits.position() - 8 * length, length,
                    config.channel_elements.size(), has_default ? static_cast<unsigned>(default_length + 1) : 0,
                    fragmented});
            }
            config.element_extensions.push_back(static_cast<unsigned>(id));
        } else {
            const unsigned width = type == 1 ? 2 : 1; // CPE, or single channel / LFE.
            if (covered + width > signals) return "MPEG-H elements exceed signal count";
            while (covered >= group_end) group_end += config.groups[++group].signals;
            auto& element = config.channel_elements.emplace_back();
            element.type = static_cast<MpeghChannelElement::Type>(type);
            if (type == 2) {
                element.plain = true;
            } else {
                const auto error = channel_config(bits, config.frame_length_index >= 2,
                                                  signals, group_end - covered, element);
                if (!error.empty()) return error;
                config.plain_channel_pair = signals == 2 && type == 1 && element.plain;
            }
            covered += width;
        }
    }
    if (covered != signals) return "MPEG-H elements do not cover declared signals";
    return {};
}

// MAE groups reference metadata elements, not the indices of Signals3d().
Error read_group(BitReader& bits, MpeghGroup& group, std::bitset<128>& seen) {
    unsigned count;
    bool contiguous;
    if (!read(bits, 7, group.id) || !flag(bits, group.allow_on_off) || !flag(bits, group.default_on) ||
        !flag(bits, group.allow_position) || (group.allow_position && !read(bits, 32, group.position_limits)) ||
        !flag(bits, group.allow_gain) || (group.allow_gain && !read(bits, 11, group.gain_limits)) ||
        !read(bits, 7, count) || !flag(bits, contiguous))
        return "truncated MPEG-H scene group";
    unsigned member{};
    for (unsigned i = 0; i <= count; ++i) {
        if (i && contiguous) ++member;
        else if (!read(bits, 7, member)) return "truncated MPEG-H scene member";
        if (member >= seen.size() || seen[member]) return "invalid MPEG-H scene member";
        seen.set(member);
        group.members.push_back(member);
    }
    return {};
}

// ISO/IEC 23008-9 §5.31. A group's position in the directory is
// independent of its signalled ID and of all signal group indices.
struct SceneIndex {
    std::array<const MpeghGroup*, 128> groups{};
    std::array<const MpeghSwitchGroup*, 32> switches{};
    std::array<std::bitset<32>, 128> membership{};
};

bool complete_groups(const MpeghGroup& member, std::span<const unsigned> sizes) {
    std::bitset<128> selected;
    for (const auto id : member.members) selected.set(id);
    unsigned first{};
    for (const auto size : sizes) {
        if (first >= selected.size()) break;
        unsigned count{};
        for (unsigned i = first; i < first + size && i < selected.size(); ++i)
            count += selected[i];
        if (count && count != size) return false;
        first += size;
    }
    return true;
}

Error read_switch(BitReader& bits, MpeghSwitchGroup& group, SceneIndex& directory,
                  std::span<const unsigned> sizes) {
    unsigned count;
    group.default_on = true;
    if (!read(bits, 5, group.id) || !flag(bits, group.allow_on_off) ||
        (group.allow_on_off && !flag(bits, group.default_on)) || !read(bits, 5, count))
        return "truncated MPEG-H switch group";
    if (directory.switches[group.id]) return "duplicate MPEG-H switch group";
    directory.switches[group.id] = &group;
    for (unsigned i = 0; i <= count; ++i) {
        unsigned id;
        if (!read(bits, 7, id)) return "truncated MPEG-H switch group member";
        const auto* member = directory.groups[id];
        if (!member || !member->allow_on_off || directory.membership[id][group.id])
            return "invalid MPEG-H switch group member";
        if (!complete_groups(*member, sizes)) return "incomplete MPEG-H switch signal group";
        if (i) {
            const auto* first = directory.groups[group.members.front()];
            if (member->allow_position != first->allow_position || member->allow_gain != first->allow_gain ||
                member->position_limits != first->position_limits || member->gain_limits != first->gain_limits)
                return "inconsistent MPEG-H switch interaction limits";
        }
        directory.membership[id].set(group.id);
        group.members.push_back(id);
    }
    if (!read(bits, 7, group.default_group) || !directory.membership[group.default_group][group.id])
        return "invalid MPEG-H switch group default";
    return {};
}

Error read_conditions(BitReader& bits, std::vector<MpeghCondition>& conditions, bool downmix) {
    unsigned count;
    if (!read(bits, 4, count)) return "truncated MPEG-H preset";
    for (unsigned i = 0; i <= count; ++i) {
        auto& condition = conditions.emplace_back();
        if ((downmix && !flag(bits, condition.switch_group)) ||
            !read(bits, condition.switch_group ? 5 : 7, condition.reference_id) || !flag(bits, condition.on))
            return "truncated MPEG-H preset condition";
        if (condition.on) {
            bool gain, position;
            if (!flag(bits, condition.disable_gain) || !flag(bits, gain) ||
                (gain && !read(bits, 8, condition.gain.emplace())) ||
                !flag(bits, condition.disable_position) || !flag(bits, position) ||
                (position && !read(bits, 18, condition.position.emplace())))
                return "truncated MPEG-H preset controls";
            condition.requires_gain = !condition.disable_gain || gain;
            condition.requires_position = !condition.disable_position || position;
        }
    }
    return {};
}

Error check_conditions(const SceneIndex& directory, const std::vector<MpeghCondition>& conditions) {
    std::bitset<128> groups;
    std::bitset<32> switches;
    for (const auto& condition : conditions) {
        const auto id = condition.reference_id;
        const MpeghGroup* target;
        if (condition.switch_group) {
            if (id >= directory.switches.size() || switches[id] || !directory.switches[id] ||
                !directory.switches[id]->allow_on_off)
                return "invalid MPEG-H preset switch reference";
            switches.set(id);
            target = directory.groups[directory.switches[id]->default_group];
        } else {
            target = directory.groups[id];
            if (!target || !target->allow_on_off || groups[id] || (switches & directory.membership[id]).any())
                return "invalid MPEG-H preset group reference";
            groups.set(id);
            switches |= directory.membership[id];
        }
        if ((condition.requires_gain && !target->allow_gain) ||
            (condition.requires_position && !target->allow_position))
            return "MPEG-H preset exceeds interaction permissions";
    }
    return {};
}

Error preset_extension(BitReader bits, const SceneIndex& directory, MpeghScene& scene) {
    for (auto& preset : scene.presets) {
        bool switches, downmix;
        if (!flag(bits, switches)) return "truncated MPEG-H preset extension";
        if (switches) {
            for (auto& condition : preset.conditions)
                if (!flag(bits, condition.switch_group)) return "truncated MPEG-H preset switch flag";
        }
        if (!flag(bits, downmix)) return "truncated MPEG-H downmix flag";
        if (!downmix) continue;
        unsigned count;
        if (!read(bits, 5, count)) return "truncated MPEG-H downmix count";
        preset.downmixes.reserve(count);
        for (unsigned i = 0; i < count; ++i) {
            auto& mix = preset.downmixes.emplace_back();
            if (!read(bits, 7, mix.id)) return "truncated MPEG-H preset downmix ID";
            if (auto error = read_conditions(bits, mix.conditions, true); !error.empty()) return error;
            if (auto error = check_conditions(directory, mix.conditions); !error.empty()) return error;
        }
    }
    if (bits.remaining_bits() >= 8) return "trailing MPEG-H preset extension data";
    return {};
}

Error loudness_compensation(BitReader bits, MpeghScene& scene) {
    constexpr Error truncated = "truncated MPEG-H loudness compensation";
    auto& data = scene.compensation.emplace();
    bool present;
    if (!flag(bits, present)) return truncated;
    if (present) {
        data.group_loudness.resize(scene.groups.size());
        for (auto& level : data.group_loudness)
            if (!read(bits, 8, level)) return truncated;
    }
    const auto parameters = [&](MpeghLoudnessCompensation::Parameters& params) -> bool {
        bool mask, limits;
        if (!flag(bits, mask)) return false;
        if (!mask) return true;
        params.included.reserve(scene.groups.size());
        for (std::size_t i = 0; i < scene.groups.size(); ++i) {
            bool included;
            if (!flag(bits, included)) return false;
            params.included.push_back(included);
        }
        return flag(bits, limits) && (!limits || (read(bits, 4, params.min_gain) && read(bits, 4, params.max_gain)));
    };
    if (!parameters(data.defaults)) return truncated;
    data.presets.resize(scene.presets.size());
    for (auto& preset : data.presets)
        if (!parameters(preset)) return truncated;
    if (bits.remaining_bits() >= 8) return "trailing MPEG-H loudness compensation data";
    return {};
}

Error scene_directory(BitReader& bits, MpeghScene& scene, std::span<const unsigned> sizes) {
    bool has_id;
    if (!flag(bits, has_id) || (has_id && !read(bits, 8, scene.id.emplace())))
        return "truncated MPEG-H scene ID";
    unsigned count;
    SceneIndex directory;
    std::bitset<128> members;
    std::bitset<32> presets;
    if (!read(bits, 7, count)) return "truncated MPEG-H scene group count";
    scene.groups.reserve(count);
    for (unsigned i = 0; i < count; ++i) {
        auto& group = scene.groups.emplace_back();
        if (auto error = read_group(bits, group, members); !error.empty()) return error;
        if (directory.groups[group.id]) return "duplicate MPEG-H scene group";
        directory.groups[group.id] = &group;
    }
    if (!read(bits, 5, count)) return "truncated MPEG-H switch group count";
    scene.switch_groups.reserve(count);
    for (unsigned i = 0; i < count; ++i) {
        auto& group = scene.switch_groups.emplace_back();
        if (auto error = read_switch(bits, group, directory, sizes); !error.empty()) return error;
    }
    if (!read(bits, 5, count)) return "truncated MPEG-H preset count";
    for (unsigned i = 0; i < count; ++i) {
        auto& preset = scene.presets.emplace_back();
        if (!read(bits, 5, preset.id) || !read(bits, 5, preset.kind)) return "truncated MPEG-H preset ID";
        if (auto error = read_conditions(bits, preset.conditions, false); !error.empty()) return error;
        if (presets[preset.id]) return "duplicate MPEG-H preset";
        presets.set(preset.id);
    }
    if (!read(bits, 4, count)) return "truncated MPEG-H scene data count";
    std::bitset<16> types;
    for (unsigned i = 0; i < count; ++i) {
        unsigned type, bytes;
        if (!read(bits, 4, type) || !read(bits, 16, bytes)) return "truncated MPEG-H scene data header";
        if (types[type]) return "duplicate MPEG-H scene data type";
        types.set(type);
        auto payload = bits;
        if (!bits.skip(bytes * 8)) return "truncated MPEG-H scene data set";
        if (type == 8 || type == 9) {
            (void)payload.limit(bytes * 8);
            const auto error = type == 8 ? preset_extension(payload, directory, scene)
                                         : loudness_compensation(payload, scene);
            if (!error.empty()) return error;
        }
        scene.data_types.push_back(type);
    }
    // The extension above distinguishes switch IDs from ordinary group IDs.
    for (const auto& preset : scene.presets)
        if (auto error = check_conditions(directory, preset.conditions); !error.empty()) return error;
    return {};
}

Error read_scene(BitReader bits, bool main_stream, MpeghScene& scene, std::span<const unsigned> sizes) {
    if (!flag(bits, scene.main_stream)) return "truncated MPEG-H scene";
    if (scene.main_stream != main_stream) return "MPEG-H scene role disagrees with stream";
    if (scene.main_stream) {
        if (const auto error = scene_directory(bits, scene, sizes); !error.empty()) return error;
    } else {
        if (!read(bits, 7, scene.element_offset)) return "truncated MPEG-H metadata element offset";
        ++scene.element_offset;
    }
    if (!read(bits, 7, scene.max_element_id)) return "truncated MPEG-H metadata element limit";
    if (bits.remaining_bits() >= 8) return "trailing MPEG-H scene data";
    return {};
}

// downmixConfig() of configuration extension 1, as parsed by both open
// MPEG-H decoders (libmpegh f7ff0ac and Fraunhofer mpeghdec 4448b69).
// Matrices stay coded here. They are decoded against the input and
// output geometry once a target layout has been chosen.
Error read_downmix(BitReader bits, MpeghDownmixConfig& config) {
    if (!read(bits, 2, config.type)) return "truncated MPEG-H downmix configuration";
    if (config.type == 3) return "reserved MPEG-H downmix configuration type";
    if (config.type != 1) {
        if (!flag(bits, config.passive) || (!config.passive && !read(bits, 3, config.phase_align)) ||
            !flag(bits, config.immersive))
            return "truncated MPEG-H downmix rules";
    }
    if (config.type != 0) {
        unsigned count;
        if (!read(bits, 5, count)) return "truncated MPEG-H downmix ID count";
        config.targets.reserve(count);
        for (unsigned i = 0; i < count; ++i) {
            auto& target = config.targets.emplace_back();
            if (!read(bits, 7, target.id) || !read(bits, 2, target.type) || !read(bits, 6, target.cicp))
                return "truncated MPEG-H downmix ID";
            if (target.type > 1) return "reserved MPEG-H downmix type";
            if (target.type == 0) continue;
            std::uint64_t matrices;
            if (!escaped_value(bits, {1, 3, 0}, matrices)) return "truncated MPEG-H downmix matrix count";
            for (std::uint64_t m = 0; m <= matrices; ++m) {
                auto& matrix = target.matrices.emplace_back();
                std::uint64_t groups, length;
                if (!escaped_value(bits, {1, 4, 4}, groups)) return "truncated MPEG-H downmix group count";
                for (std::uint64_t g = 0; g <= groups; ++g) {
                    unsigned id;
                    if (!read(bits, 5, id)) return "truncated MPEG-H downmix group ID";
                    matrix.groups.push_back(id);
                }
                if (!escaped_value(bits, {8, 8, 12}, length)) return "truncated MPEG-H downmix matrix length";
                matrix.bit_offset = bits.position();
                matrix.bits = static_cast<std::size_t>(length);
                if (!bits.skip(matrix.bits)) return "truncated MPEG-H downmix matrix";
            }
        }
    }
    if (bits.remaining_bits() >= 8) return "trailing MPEG-H downmix configuration data";
    return {};
}

bool low_complexity(const MpeghConfig& config) noexcept {
    return mpegh::complexity_level(config.profile_level) != 0;
}

bool has_preroll(const MpeghConfig& config) noexcept {
    return !config.element_extensions.empty() && config.element_extensions.front() == 3;
}

Error read_config(BitReader bits, bool main_stream, MpeghEvent& event, std::vector<unsigned>& sizes) {
    auto& config = event.config.emplace();
    unsigned frequency;
    if (!read(bits, 8, config.profile_level) || !read(bits, 5, frequency))
        return "truncated MPEG-H configuration";
    if (frequency == 31) {
        if (!read(bits, 24, config.sample_rate)) return "truncated MPEG-H sampling frequency";
    } else {
        config.sample_rate = rates[frequency];
    }
    if (!config.sample_rate) return "invalid MPEG-H sampling frequency";
    bool reserved;
    if (!read(bits, 3, config.frame_length_index) || !flag(bits, reserved) ||
        !flag(bits, config.receiver_delay_compensation))
        return "truncated MPEG-H configuration flags";
    if (reserved || config.frame_length_index > 4) return "reserved MPEG-H configuration field";
    if (const auto error = read_layout(bits, config.reference_layout); !error.empty()) return error;
    unsigned signals{};
    if (const auto error = read_groups(bits, config, signals); !error.empty()) return error;
    if (const auto error = read_elements(bits, config, signals); !error.empty()) return error;

    // SAOC transport counts do not establish metadata element IDs.
    for (const auto& group : config.groups) {
        if (group.type == 2) break;
        sizes.push_back(group.type == 3 ? 1 : group.signals);
    }
    bool extensions;
    if (!flag(bits, extensions)) return "truncated MPEG-H config extension flag";
    if (extensions) {
        std::uint64_t count;
        if (!escaped_value(bits, {2, 4, 8}, count)) return "truncated MPEG-H config extension count";
        for (unsigned i = 0; i <= count; ++i) {
            std::uint64_t id, bytes;
            if (!escaped_value(bits, {4, 8, 16}, id) || !escaped_value(bits, {4, 8, 16}, bytes))
                return "truncated MPEG-H config extension header";
            // Extension lengths count bytes even when the payload starts mid-byte.
            auto payload = bits;
            const auto length = static_cast<std::size_t>(bytes) * 8;
            if (!bits.skip(length)) return "truncated MPEG-H config extension";
            if (id == 3) {
                if (event.scene) return "duplicate MPEG-H scene config extension";
                (void)payload.limit(length);
                const auto error = read_scene(payload, main_stream, event.scene.emplace(), sizes);
                if (!error.empty()) return error;
                if (low_complexity(config) && !config.element_lengths && !event.scene->switch_groups.empty())
                    return "MPEG-H LC embedded switch groups require element lengths";
            } else if (id == 1) {
                if (config.downmix) return "duplicate MPEG-H downmix config extension";
                (void)payload.limit(length);
                if (const auto error = read_downmix(payload, config.downmix.emplace()); !error.empty())
                    return error;
                for (const auto& target : config.downmix->targets)
                    for (const auto& matrix : target.matrices)
                        for (const auto group : matrix.groups)
                            if (group >= config.groups.size()) return "invalid MPEG-H downmix signal group";
            } else if (id == 7) {
                // CompatibleProfileLevelSet (ISO/IEC 23008-3:2019/Amd.2 Table AMD2.3).
                // Only the lowest advertised level per profile is needed.
                (void)payload.limit(length);
                unsigned count_minus_one, padding;
                if (!read(payload, 4, count_minus_one) || !read(payload, 4, padding) ||
                    padding || bytes != count_minus_one + 2)
                    return "invalid MPEG-H compatible profile set";
                unsigned profile;
                while (read(payload, 8, profile)) {
                    if (!mpegh::baseline_profile(profile)) continue;
                    const auto level = mpegh::complexity_level(profile);
                    auto& lowest = config.compatible_baseline_level;
                    if (!lowest || level < *lowest) lowest = level;
                }
            }
            config.config_extensions.push_back(static_cast<unsigned>(id));
        }
    }
    if (bits.remaining_bits() >= 8) return "trailing MPEG-H configuration data";
    config.syntax_bits = bits.position();
    return {};
}

// ISO/IEC 23003-3:2020 Table 71. Both the extension data and the AUs
// inside it carry byte counts but can begin at any bit position.
Error read_preroll(BitReader bits, bool main_stream, bool lc, MpeghEvent& event) {
    bool present;
    if (!flag(bits, present)) return "truncated MPEG-H AudioPreRoll flag";
    event.audio_bit_offset = bits.position();
    if (!present) return {};
    bool use_default;
    unsigned bytes;
    if (!flag(bits, use_default) || use_default || !read(bits, 8, bytes))
        return "invalid MPEG-H AudioPreRoll extension header";
    if (bytes == 255) {
        unsigned extra;
        if (!read(bits, 16, extra)) return "truncated MPEG-H AudioPreRoll length";
        bytes = 253 + extra;
    }
    if (!bits.limit(bytes * 8)) return "truncated MPEG-H AudioPreRoll payload";
    event.audio_bit_offset = bits.position() + bits.remaining_bits();
    auto& preroll = event.preroll.emplace();
    std::uint64_t size;
    if (!escaped_value(bits, {4, 4, 8}, size)) return "truncated MPEG-H AudioPreRoll config length";
    bool embedded_preroll = true;
    if (size) {
        preroll.config_bit_offset = bits.position();
        preroll.config_bytes = static_cast<std::size_t>(size);
        auto config_bits = bits;
        if (!bits.skip(preroll.config_bytes * 8)) return "truncated MPEG-H AudioPreRoll config";
        (void)config_bits.limit(preroll.config_bytes * 8);
        MpeghEvent embedded;
        std::vector<unsigned> sizes;
        const auto error = read_config(config_bits, main_stream, embedded, sizes);
        if (!error.empty()) return error;
        embedded_preroll = has_preroll(*embedded.config);
    }
    std::uint64_t count;
    if (!flag(bits, preroll.apply_crossfade) || !bits.skip(1) || !escaped_value(bits, {2, 4, 0}, count))
        return "truncated MPEG-H AudioPreRoll control";
    if (lc && count > 1) return "too many MPEG-H LC pre-roll frames";
    for (unsigned i = 0; i < count; ++i) {
        if (!escaped_value(bits, {16, 16, 0}, size) || !size)
            return "invalid MPEG-H pre-roll frame length";
        MpeghPreRoll::AccessUnit unit{bits.position(), static_cast<std::size_t>(size)};
        auto header = bits;
        if (!bits.skip(unit.bytes * 8)) return "truncated MPEG-H pre-roll frame";
        (void)flag(header, unit.independent);
        if (i == 0 && !unit.independent) return "dependent first MPEG-H pre-roll frame";
        if (embedded_preroll) {
            bool nested = false;
            (void)flag(header, nested);
            if (nested) return "recursive MPEG-H AudioPreRoll";
        }
        preroll.frames.push_back(unit);
    }
    if (bits.remaining_bits() >= 8) return "trailing MPEG-H AudioPreRoll data";
    return {};
}

// ISO/IEC 23008-3:2015/Amd.3 Table P6. Restrict timing to LC and Baseline with
// 1024-sample core frames. Level 5 permits two output rates at some
// frequencies, so neither the core nor the MP4 clock identifies one.
std::optional<MpeghFrameTiming> frame_timing(const MpeghConfig& config) {
    const auto level = mpegh::complexity_level(config.profile_level);
    if (config.frame_length_index != 1 || !level) return {};
    const bool high = level == 5;
    const unsigned hz = config.sample_rate;
    unsigned count;
    switch (hz) {
    case 96000: case 88200: if (!high) return {}; count = 1024; break;
    case 64000: case 58800: if (!high) return {}; count = 1536; break;
    case 48000: case 44100: if (high) return {}; count = 1024; break;
    case 32000: case 29400: if (high) return {}; count = 1536; break;
    case 24000: case 22050: count = 2048; break;
    case 16000: case 14700: count = 3072; break;
    default: return {};
    }
    return MpeghFrameTiming{hz * count / 1024, count, 0, count};
}

Error read_frame(BitReader bits, bool main_stream, bool preroll, bool lc, MpeghEvent& event) {
    if (!flag(bits, event.independent)) return "missing MPEG-H frame header";
    event.audio_bit_offset = bits.position();
    if (preroll) return read_preroll(bits, main_stream, lc, event);
    return {};
}
} // namespace

MpeghEvent inspect_mpegh_config(std::span<const std::uint8_t> bytes) {
    MpeghEvent event;
    std::vector<unsigned> sizes;
    if (const auto error = read_config(BitReader(bytes), true, event, sizes); !error.empty())
        return {.error = error};
    return event;
}

MpeghEvent inspect_mpegh_frame(std::span<const std::uint8_t> bytes, const MpeghConfig& config) {
    MpeghEvent event;
    const auto error = read_frame(BitReader(bytes), true, has_preroll(config), low_complexity(config), event);
    if (!error.empty()) return {.error = error};
    event.timing = frame_timing(config);
    return event;
}

MpeghEvent MpeghStream::push(const MhasPacket& packet, std::uint64_t offset) {
    if (crc_label_ && *crc_label_ != packet.label) return {.error = "MHAS CRC label mismatch"};
    MpeghEvent event;
    if (packet.type == 17) {
        auto& trim = event.truncation.emplace();
        BitReader bits(packet.payload);
        bool reserved;
        if (!flag(bits, trim.active) || !flag(bits, reserved) || reserved ||
            !flag(bits, trim.from_begin) || !read(bits, 13, trim.samples) || bits.remaining_bits())
            return {.error = "invalid MPEG-H audio truncation"};
    }
    // PCM side streams have their own end markers (ATSC A/342-3 A.6).
    // Only coded-stream truncation waits for an MPEG-H frame.
    if (packet.type == 1 || packet.type == 2 || packet.type == 3 || (packet.type == 17 && packet.label <= 2048)) {
        // A group of 16 configuration labels identifies one stream. Retiring
        // the previous label prevents a late frame from reusing an old config.
        const auto track = std::find_if(tracks_.begin(), tracks_.end(), [&](const Track& t) {
            return stream_group(t.label) == stream_group(packet.label);
        });
        if (packet.type == 1) {
            if (track != tracks_.end() && track->truncation)
                return {.error = "MPEG-H configuration interrupts pending truncation"};
            Track next{packet.label, offset};
            const auto error = read_config(BitReader(packet.payload), packet.label <= 16, event, next.group_sizes);
            if (!error.empty()) return {.error = error};
            next.preroll = has_preroll(*event.config);
            next.low_complexity = low_complexity(*event.config);
            next.unsized_baseline = next.low_complexity && mpegh::uses_baseline(*event.config) &&
                                    !event.config->element_lengths;
            next.timing = frame_timing(*event.config);
            event.config_offset = offset;
            if (event.scene) next.scene_offset = offset;
            if (track != tracks_.end()) {
                *track = std::move(next);
            } else {
                if (tracks_.size() == 128) return {.error = "MPEG-H inspection stream limit exceeded"};
                tracks_.push_back(std::move(next));
            }
        } else {
            if (track == tracks_.end() || track->label != packet.label)
                return {.error = "MPEG-H packet has no matching configuration"};
            event.config_offset = track->config_offset;
            BitReader bits(packet.payload);
            if (packet.type == 3) {
                const auto error = read_scene(bits, packet.label <= 16, event.scene.emplace(), track->group_sizes);
                if (!error.empty()) return {.error = error};
                if (track->unsized_baseline && !event.scene->switch_groups.empty())
                    return {.error = "MPEG-H Baseline switch groups require element lengths"};
                track->scene_offset = offset;
            } else if (packet.type == 17) {
                if (track->truncation) return {.error = "duplicate MPEG-H truncation before frame"};
                if (track->timing && event.truncation->active &&
                    event.truncation->samples > track->timing->frame_samples)
                    return {.error = "MPEG-H truncation exceeds frame"};
                track->truncation = event.truncation;
            } else {
                const auto error = read_frame(bits, packet.label <= 16, track->preroll, track->low_complexity, event);
                if (!error.empty()) return {.error = error};
                event.truncation = std::exchange(track->truncation, std::nullopt);
                event.timing = track->timing;
                if (event.timing && event.truncation && event.truncation->active) {
                    event.timing->samples -= event.truncation->samples;
                    if (event.truncation->from_begin) event.timing->first_sample = event.truncation->samples;
                }
                event.scene_offset = track->scene_offset;
            }
        }
    }
    if (packet.type == 9 || packet.type == 10) crc_label_ = packet.label;
    else crc_label_.reset();
    return event;
}

std::string_view MpeghStream::finish() const noexcept {
    if (crc_label_) return "missing MHAS packet after CRC";
    for (const auto& track : tracks_)
        if (track.truncation) return "missing MPEG-H frame after audio truncation";
    return {};
}

namespace {
constexpr std::size_t metadata_limit = 64u << 20;
} // namespace

// ISO/IEC 23003-3, UsacExtElement(). Presence and length gate the
// segment flags. Neither the flags nor the header count as payload bytes.
Error mpegh::read_extension(BitReader& bits, unsigned default_bytes, bool fragmented, Extension& extension) {
    bool present, use_default;
    if (!flag(bits, present)) return "truncated MPEG-H extension presence";
    if (!present) return {};
    if (!flag(bits, use_default)) return "truncated MPEG-H extension length flag";
    unsigned length = default_bytes;
    if (use_default) {
        if (!length) return "missing MPEG-H extension default length";
    } else {
        if (!read(bits, 8, length)) return "truncated MPEG-H extension length";
        if (length == 255) {
            if (!read(bits, 16, length)) return "truncated MPEG-H escaped extension length";
            length += 253;
        }
    }
    if (length && fragmented && (!flag(bits, extension.start) || !flag(bits, extension.end)))
        return "truncated MPEG-H metadata segment flags";
    extension.payload = bits;
    if (!bits.skip(length * 8)) return "truncated MPEG-H extension payload";
    (void)extension.payload->limit(length * 8);
    return {};
}

Error mpegh::fd_entry(std::span<const std::uint8_t> payload, const MpeghEvent& event,
                      std::span<const std::uint8_t> config, bool started, std::optional<FdPreRoll>& prior) {
    if (!event.independent && (!started || event.preroll)) return "unsupported dependent MPEG-H entry point";
    if (!event.preroll) return {};
    const auto& pre = *event.preroll;
    if (pre.config_bytes) {
        if (pre.config_bytes != config.size()) return "unsupported MPEG-H preroll configuration change";
        BitReader embedded(payload);
        if (!embedded.skip(pre.config_bit_offset)) return "truncated MPEG-H preroll configuration";
        for (const auto byte : config) {
            unsigned value;
            if (!read(embedded, 8, value) || value != byte)
                return "unsupported MPEG-H preroll configuration change";
        }
    }
    if (!pre.frames.empty()) {
        const auto& au = pre.frames.front();
        auto audio = BitReader::from_range({payload, au.bit_offset, au.bytes * 8});
        // read_preroll verified independence and no nested AudioPreRoll.
        if (!audio || !audio->skip(2)) return "truncated MPEG-H pre-roll frame";
        prior = FdPreRoll{*audio, !started};
    }
    return {};
}

struct MpeghMetadataAssembler::Track {
    struct Element {
        MpeghMetadataElement header;
        MpeghMetadataPayload block;
    };
    std::uint64_t label{}, au{};
    std::vector<std::uint8_t> config;
    std::vector<Element> elements; // Through the final OAM or HOA, including any preceding FILL.
    std::unique_ptr<mpegh::Prefix> prefix;
    bool started{};

    bool pending() const noexcept {
        return std::ranges::any_of(elements, [](const auto& e) { return e.block.segments != 0; });
    }

    std::size_t plan_bytes() const noexcept {
        return config.size() + elements.size() * sizeof(Element) + (prefix ? prefix->bytes() : 0);
    }
};

MpeghMetadataAssembler::MpeghMetadataAssembler() = default;
MpeghMetadataAssembler::~MpeghMetadataAssembler() = default;

Error MpeghMetadataAssembler::configure(std::uint64_t label, const MpeghConfig& config,
                                        std::span<const std::uint8_t> config_bytes) {
    return configure(label, config, config_bytes, nullptr);
}

Error MpeghMetadataAssembler::configure(std::uint64_t label, const MpeghConfig& config,
                                        std::span<const std::uint8_t> config_bytes, PrefixFactory make_prefix) {
    const auto current = std::ranges::find_if(tracks_, [&](const Track& t) {
        return stream_group(t.label) == stream_group(label);
    });
    Track next;
    next.label = label;
    auto retained = retained_;
    if (current != tracks_.end()) {
        if (current->label == label && std::ranges::equal(current->config, config_bytes)) return {};
        if (current->pending()) return "MPEG-H configuration interrupts metadata segments";
        next.au = current->au;
        retained -= current->plan_bytes();
    } else if (tracks_.size() == 128) {
        return "MPEG-H inspection stream limit exceeded";
    }

    // Spectra beyond the last requested payload never need inspection.
    auto left = config.object_metadata.size() + config.hoa_metadata.size();
    std::size_t fills{}, objects{}, fields{};
    if (left) {
        if (config_bytes.empty()) return "missing MPEG-H metadata configuration bytes";
        if (config_bytes.size() > metadata_limit - retained) return "MPEG-H metadata limit exceeded";
        next.config.assign(config_bytes.begin(), config_bytes.end());
    }
    for (const auto type : config.element_extensions) {
        if (!left) break;
        if (type == 3) continue; // frame.audio_bit_offset already skips AudioPreRoll.
        if (type != 0 && type != 5 && type != 7)
            return "unsupported extension preceding MPEG-H metadata";
        const auto& list = type == 0 ? config.fill_elements : type == 5 ? config.object_metadata : config.hoa_metadata;
        const auto index = type == 0 ? fills++ : type == 5 ? objects++ : fields++;
        if (index >= list.size()) return "inconsistent MPEG-H extension layout";
        const auto& element = list[index];
        if (sizeof(Track::Element) > metadata_limit - retained - next.plan_bytes())
            return "MPEG-H metadata limit exceeded";
        next.elements.push_back({element, {type, static_cast<unsigned>(index)}});
        if (type != 0) --left;
    }
    if (left) return "inconsistent MPEG-H extension layout";
    const auto preceding = next.elements.empty() ? 0 : next.elements.back().header.preceding_elements;
    if (preceding && !config.element_lengths) {
        if (!make_prefix) return "unsupported unsized audio before MPEG-H metadata";
        if (const auto error = make_prefix(config, preceding, next.prefix); !error.empty()) return error;
        if (next.plan_bytes() > metadata_limit - retained) return "MPEG-H metadata limit exceeded";
    }
    retained_ = retained + next.plan_bytes();
    if (current == tracks_.end()) tracks_.push_back(std::move(next));
    else *current = std::move(next);
    return {};
}

MpeghMetadataResult MpeghMetadataAssembler::frame(
    std::uint64_t label, std::span<const std::uint8_t> payload, const MpeghEvent& event) {
    if (!event.error.empty()) return {event.error};
    const auto track = std::ranges::find(tracks_, label, &Track::label);
    if (track == tracks_.end()) return {"missing MPEG-H metadata configuration"};
    MpeghMetadataResult result{.au = track->au};
    BitReader current(payload);
    if (!event.audio_bit_offset || !current.skip(event.audio_bit_offset)) return {"invalid MPEG-H audio offset"};

    // Check the entire prefix before publishing fragments or advancing
    // prediction. Hidden frames prime spectra only, never metadata.
    std::size_t total = retained_;
    std::vector<MpeghMetadataPayload*> destinations;
    const auto scan = [&](BitReader bits, bool hidden) -> Error {
        std::size_t preceding = 0;
        for (auto& element : track->elements) {
            while (preceding < element.header.preceding_elements) {
                if (track->prefix) {
                    const auto error = track->prefix->read(bits, preceding, event.independent);
                    if (!error.empty()) return error;
                } else {
                    unsigned n;
                    if (!read(bits, 16, n) || !bits.skip(n)) return "truncated MPEG-H channel element";
                }
                ++preceding;
            }
            if (hidden && preceding == track->elements.back().header.preceding_elements) break;
            mpegh::Extension ext;
            const auto error = read_extension(bits, element.header.default_bytes, element.header.fragmented, ext);
            if (!error.empty()) return error;
            auto& block = element.block;
            if (hidden || !ext.bytes() || block.type == 0) continue;
            MpeghMetadataSegment part{block.type, block.index, ext.payload->position(), ext.bytes(), ext.start, ext.end};
            if (part.start && block.segments) return "MPEG-H metadata start interrupts open segment";
            if (!part.start && !block.segments) return "MPEG-H metadata continuation without start";
            if (part.bytes > metadata_limit - total) return "MPEG-H metadata limit exceeded";
            total += part.bytes;
            result.fragments.push_back(part);
            destinations.push_back(&block);
        }
        return {};
    };
    if (track->prefix) {
        std::optional<mpegh::FdPreRoll> prior;
        const auto error = mpegh::fd_entry(payload, event, track->config, track->started, prior);
        if (!error.empty()) return {error};
        // A failed cold attempt may have primed the hidden AU. Retrying
        // must start cold even when the replacement has no pre-roll.
        if (!track->started) track->prefix->reset();
        if (prior && prior->cold) {
            if (const auto e = scan(prior->audio, true); !e.empty()) return {e};
            track->prefix->commit();
        }
    }
    if (const auto error = scan(current, false); !error.empty()) return {error};
    if (track->prefix) {
        track->prefix->commit();
        track->started = true;
    }
    for (std::size_t i = 0; i < result.fragments.size(); ++i) {
        const auto& part = result.fragments[i];
        auto& block = *destinations[i];
        if (part.start) block.first_au = track->au;
        ++block.segments;
        auto data = *BitReader::from_range({payload, part.bit_offset, part.bytes * 8});
        std::uint64_t byte;
        while (data.read(8, byte)) block.bytes.push_back(static_cast<std::uint8_t>(byte));
        if (part.end) {
            block.last_au = track->au;
            total -= block.bytes.size();
            result.payloads.push_back(std::exchange(block, MpeghMetadataPayload{part.type, part.index}));
        }
    }
    retained_ = total;
    ++track->au;
    return result;
}

Error MpeghMetadataAssembler::finish() const noexcept {
    for (const auto& track : tracks_)
        if (track.pending()) return "unfinished MPEG-H metadata segments";
    return {};
}

void MpeghMetadataAssembler::reset() noexcept {
    tracks_.clear();
    retained_ = 0;
}

} // namespace ooa
