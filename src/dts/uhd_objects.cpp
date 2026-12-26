// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_objects.hpp>

#include "uhd_fields.hpp"
#include "uhd_layout.hpp"
#include "uhd_rem.hpp"
#include "uhd_static.hpp"
#include "spatial_codes.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cmath>
#include <map>
#include <ranges>
#include <utility>

namespace ooa {
namespace {

using namespace std::string_view_literals;
constexpr auto truncated = "short_dts_uhd_object_metadata"sv;
constexpr auto bad_index = "invalid_dts_uhd_source_index"sv;
constexpr unsigned group_start = 224;

using IndexWidth = DtsUhdIndexWidth;

struct Fields {
    BitReader bits;
    IndexWidth index_width{};
    DtsUhdNewPoints new_points{};
    bool interactive_limits{};

    unsigned read(unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw truncated;
        return static_cast<unsigned>(value);
    }

    unsigned id() { return read(read(1) ? 8 : 4); }

    unsigned variable(std::array<unsigned, 4> widths, bool add_offset = true) {
        const auto value = dts::variable(bits, widths, add_offset);
        if (!value) throw truncated;
        return *value;
    }

    // TS 103 491 §5.2.3.2. Presence persists for the lifetime of the
    // parameter. Only azimuth requires a first code without an update flag.
    std::optional<unsigned> update(bool first, bool& present, unsigned width,
                                   bool predefined = true) {
        if (first) present = read(1) != 0;
        if (present && ((first && !predefined) || read(1))) return read(width);
        return {};
    }
};

// TS 103 491 §5.2.2.3. The measurement grid tightens to 0.25 dB
// around the operating range and expands again near full scale.
double integrated_loudness(unsigned index) {
    const int code = static_cast<int>(index);
    if (code <= 5) return -61 + 3 * code;
    if (code <= 8) return -46 + 2 * (code - 5);
    if (code <= 18) return -40 + (code - 8);
    if (code <= 24) return -30 + 0.5 * (code - 18);
    if (code <= 48) return -27 + 0.25 * (code - 24);
    if (code <= 52) return -21 + 0.5 * (code - 48);
    if (code <= 58) return -19 + (code - 52);
    if (code <= 60) return -13 + 2 * (code - 58);
    return -9 + 3 * (code - 60);
}

// Table 7-25. A missing per-object limits bit and a cleared bit
// select the same preset. Only point objects carry angle limits.
DtsUhdInteraction read_interaction(Fields& f, bool positioned) {
    if (!f.interactive_limits || !f.read(1)) return {.max_boost_db = 6};
    constexpr unsigned boost[]{0, 3, 6, 12};
    constexpr unsigned attenuation[]{0, 3, 6, 9, 12, 20, 30, 200};
    constexpr unsigned angle[]{0, 15, 30, 45, 60, 90, 120, 180};
    DtsUhdInteraction limits{true, boost[f.read(2)], attenuation[f.read(3)]};
    if (positioned) {
        limits.max_azimuth_delta = angle[f.read(3)];
        limits.max_elevation_delta = angle[f.read(3)];
    }
    return limits;
}

// TS 103 491 §§7.8.11.18–19. Keep the matrix sparse and retain the
// transmitted input order. Output rows are always indexed by ACN.
DtsUhdHoa read_hoa(Fields& f, unsigned id, unsigned chunk, unsigned first, unsigned count) {
    DtsUhdHoa field;
    field.object_id = id;
    field.audio_chunk_index = chunk;
    field.first_waveform = first;
    field.waveform_count = count;
    field.adapter = f.read(3);
    constexpr auto bad_count = "invalid_dts_uhd_hoa_waveforms"sv;
    const auto identity = [&](unsigned acn) {
        field.terms.push_back({static_cast<unsigned>(field.terms.size()), acn, 1});
    };
    switch (field.adapter) {
    case 0: { // Complete (N + 1)^2 AmbiX basis.
        const auto width = static_cast<unsigned>(std::sqrt(count));
        if (width * width != count) throw bad_count;
        field.order = width - 1;
        for (unsigned acn = 0; acn < count; ++acn) identity(acn);
        break;
    }
    case 1:
    case 2:
        if (count != field.adapter + 2) throw bad_count;
        // Table 5-1's literal SQRT2Q1DOT15 differs from mathematical
        // sqrt(2). Table 7-31 and §7.8.11.19.1 give WXY and WXYZ.
        field.order = 1;
        field.terms = {{0, 0, 62725.0 / 32768}, {1, 3, 1}, {2, 1, 1}};
        if (count == 4) field.terms.push_back({3, 2, 1});
        break;
    case 3: {
        field.order = f.read(2) + 1;
        const unsigned rows = (field.order + 1) * (field.order + 1);
        for (unsigned input = 0; input < count; ++input) {
            // The low bit selects the first row. The signed Q1.15
            // coefficient is twice the positive scale in §5.2.2.1.
            for (unsigned mask = f.read(rows); mask; mask &= mask - 1) {
                const double sign = f.read(1) ? -1.0 : 1.0;
                const double scale = dts::uhd_gain(f.read(6), "invalid_dts_uhd_hoa_coefficient"sv);
                field.terms.push_back({input, static_cast<unsigned>(std::countr_zero(mask)), sign * 2 * scale});
            }
        }
        break;
    }
    case 4:
    case 5:
    case 6: {
        unsigned vertical = 0;
        if (field.adapter == 6) {
            // Table 7-31: mHnV has (m+1)^2 - (m-n)^2 inputs.
            // The tabulated pairs cover 2 <= m <= 5, 1 <= n < m.
            for (unsigned m = 2; m <= 5; ++m) {
                for (unsigned n = 1; n < m; ++n) {
                    if ((m + 1) * (m + 1) - (m - n) * (m - n) == count) {
                        field.order = m;
                        vertical = n;
                    }
                }
            }
            if (!vertical) throw bad_count;
        } else {
            const unsigned base = field.adapter == 4 ? 1 : 2; // mH0V or mH1P
            // A horizontal field can be W alone. A Z component in
            // mH1P requires at least first order.
            if (count % 2 != base % 2 || (field.adapter == 5 && count < 4)) throw bad_count;
            field.order = (count - base) / 2;
            if (field.order > 4) throw "unsupported_dts_uhd_hoa_order"sv;
        }
        for (int n = 0; n <= static_cast<int>(field.order); ++n) {
            for (int m = -n; m <= n; ++m) {
                const auto acn = static_cast<unsigned>(n * (n + 1) + m);
                if (n - std::abs(m) <= static_cast<int>(vertical) || (field.adapter == 5 && acn == 2))
                    identity(acn);
            }
        }
        break;
    }
    default:
        throw "unsupported_dts_uhd_hoa_adapter"sv;
    }
    return field;
}

double decode_radius(unsigned code) {
    if (code <= 32) return code / 32.0;
    const double distance = (code - 32.0) / 8;
    return 1 + distance * distance;
}

unsigned spread_degrees(unsigned code) {
    return code < 7 ? code * 3 : (code - 3) * 6;
}

struct Source {
    bool radius{}, azimuth{}, elevation{}, radius_aux{}, spread_one{}, spread_two{};
    DtsUhdPoint point;

    // §7.8.11.28. Angles are signed Q1 degrees on a 1.5-degree grid.
    void position(Fields& f, bool first, bool composite, bool enhanced) {
        // Tables 7-34 and 7-35: descriptor 17 tags each source once.
        if (first && composite && f.read(3) != 0)
            throw "unsupported_dts_uhd_renderer_source"sv;
        if (const auto r = f.update(first, radius, 6)) point.radius = decode_radius(*r);
        if (const auto a = f.update(first, azimuth, 8, false))
            point.azimuth_degrees = dts::azimuth_degrees(*a);
        if (const auto e = f.update(first, elevation, 7))
            point.elevation_degrees = dts::elevation_degrees(*e);
        // Table 7-34. Each parameter has its own presence flag and
        // prediction history. An absent auxiliary radius follows the source.
        if (enhanced) {
            if (const auto r = f.update(first, radius_aux, 6)) point.radius_aux = decode_radius(*r);
            if (const auto a = f.update(first, spread_one, 6)) point.spread_one = spread_degrees(*a);
            if (const auto b = f.update(first, spread_two, 6)) point.spread_two = spread_degrees(*b);
        }
        if (!radius_aux) point.radius_aux = point.radius;
    }
};

struct Object {
    bool fixed{}, active{}, multipoint{}, gain_present{}, smoothing_present{};
    unsigned chunk{}, first_waveform{};
    DtsUhdObjectProperties properties;
    double gain{1.0};
    std::optional<unsigned> smoothing;
    std::vector<Source> sources;
    std::optional<DtsUhdPointControls> controls;
    // The adapter is fixed for this object's lifetime. Checkpoints
    // share it, while activity and gain prediction remain per reader.
    std::shared_ptr<const DtsUhdHoa> hoa;
    std::shared_ptr<const DtsUhdBed> bed;
    std::shared_ptr<const DtsUhdRem> rem;
    unsigned rem_inputs{}; // Zero without a rendering exception.

    // Tables 7-22 and 7-23: type 6 has one point per waveform. Type 7
    // carries a single waveform and signals its point count at each update.
    void definition(unsigned id, Fields& f) {
        const auto representation = f.read(3);
        if (representation != 0 && representation != 4 && representation != 6 && representation != 7)
            throw "unsupported_dts_uhd_representation"sv;
        multipoint = representation == 7;
        properties.object_id = id;
        properties.importance = f.read(3);
        if (f.read(1)) {
            const auto type = f.read(f.read(1) ? 3 : 5);
            if (type > 19) throw "unsupported_dts_uhd_object_type"sv;
            properties.object_type = type;
        }
        chunk = f.variable({1, 4, 4, 8});
        first_waveform = f.variable({3, 3, 4, 8});
        if (f.read(1)) {
            auto& measurement = properties.loudness.emplace();
            measurement.code = f.read(6);
            measurement.integrated_loudness = integrated_loudness(measurement.code);
            measurement.match_replaced = f.read(1) != 0;
            measurement.match_similar = f.read(1) != 0;
        }
        if (f.read(1)) properties.interaction = read_interaction(f, representation == 6 || representation == 7);
        if (representation == 0) {
            const auto index = f.read(4);
            const auto mask = index < 14 ? dts::uhd_presets[index] : f.read(index == 14 ? 16 : 32);
            auto layout = dts::uhd_layout(mask);
            if (chunk > 255 || first_waveform + layout.size() > 32)
                throw "invalid_dts_uhd_object_navigation"sv;
            if (index >= 2 && f.read(1)) {
                rem_inputs = static_cast<unsigned>(layout.size()) - std::popcount(mask & dts::uhd_lfe_bits);
                if (!rem_inputs) throw "invalid_dts_uhd_rem_channel_mask"sv;
            }
            bed = std::make_shared<const DtsUhdBed>(DtsUhdBed{id, chunk, first_waveform, mask, std::move(layout), {}, false, 0, {}});
            return;
        }
        const auto count = multipoint ? 1u : f.variable({1, 3, 3, 4}) + 1;
        // An XLL chunk holds at most two 16-channel sets (Table 4-2).
        if (chunk > 255 || first_waveform + count > 32) throw "invalid_dts_uhd_object_navigation"sv;
        if (representation == 4) {
            hoa = std::make_shared<const DtsUhdHoa>(read_hoa(f, id, chunk, first_waveform, count));
            if (f.read(1)) rem_inputs = count;
            return;
        }
        // Table 7-30 signals the matrix and enhanced renderer separately.
        // Type 7 always has one input, regardless of how many positions it carries.
        if (f.read(1)) rem_inputs = count;
        if (f.read(1)) {
            auto& config = controls.emplace();
            config.arc_cap = f.read(1) != 0;
            if (f.read(1)) config.snap_angle = std::min(360u, 12u * f.read(5));
            config.excluded_mask = f.variable({0, 12, 16, 20}, false);
            config.screen_linked = f.read(1) != 0;
        }
        if (!multipoint) sources.resize(count);
    }

    void positions(Fields& f, bool first) {
        const bool composite = properties.object_type == 17;
        if (!multipoint) {
            for (auto& source : sources) source.position(f, first, composite, controls.has_value());
            return;
        }
        const auto count = f.variable({2, 3, 4, 5}) + 1;
        // §7.8.11.22.5: the transmitted count is the current active
        // population. Only growth beyond the stored list registers IDs.
        const auto registered = sources.size();
        if (count > registered) {
            if (!first && f.new_points == DtsUhdNewPoints::strict)
                throw "unsupported_dts_uhd_source_count_change"sv;
            // Composite sources require an explicit direct-sound tag.
            if (!first && composite && f.new_points == DtsUhdNewPoints::object_defaults)
                throw "unsupported_dts_uhd_renderer_source"sv;
            sources.resize(count);
        }

        // Table 7-32. Only powers of two distinguish the two width
        // conventions. In automatic mode the caller checks both parses.
        if (f.index_width == IndexWidth::automatic && std::has_single_bit(count))
            f.index_width = IndexWidth::last_index;
        const auto width = std::bit_width(f.index_width == IndexWidth::count ? count : count - 1);
        // Clear membership while retaining the original presence bits.
        for (auto& source : sources) source.point.active = false;
        for (unsigned i = 0; i < count; ++i) {
            const unsigned index = f.read(width);
            if (index >= sources.size() || sources[index].point.active) throw bad_index;
            // New slots have no prior presence flags. Either retain
            // constructor defaults or read a complete initial definition.
            const bool define = first || (index >= registered && f.new_points == DtsUhdNewPoints::point_start);
            sources[index].position(f, define, composite, controls.has_value());
            sources[index].point.active = true;
        }
    }

    // Tables 7-32 and 7-34. An omitted point inherits the *last* point,
    // including across frames. Inherited static objects consume no bits.
    void append(unsigned id, Fields& f, bool inherited, DtsUhdObjectFrame& out, bool emit) {
        const bool start = !hoa && !bed && sources.empty();
        if (!inherited) {
            if (start) fixed = f.read(1) != 0;
            active = f.read(1) != 0;
            if (start) definition(id, f);
        }
        const auto base = out.sources.size();
        std::shared_ptr<DtsUhdRemTrack> point_mixes;
        DtsUhdRemTrack* track = nullptr;
        std::vector<double>* gains = nullptr;
        const auto publish = [&](auto& entry) {
            entry.active = active;
            track = &entry.rem;
            gains = &entry.gains;
            gains->reserve(out.duration_ticks / 512);
        };
        if (emit) out.properties.push_back(properties);
        if (emit && hoa) publish(out.hoa.emplace_back(*hoa));
        if (emit && bed) publish(out.beds.emplace_back(*bed));
        if (emit && rem_inputs) {
            if (!track) {
                point_mixes = std::make_shared<DtsUhdRemTrack>();
                track = point_mixes.get();
            }
            track->periods.reserve(out.duration_ticks / 512);
        }
        for (unsigned offset = 0; offset < out.duration_ticks; offset += 512) {
            const bool first = start && !offset;
            if (!inherited && (first || f.read(1))) {
                if (fixed && !first) throw "unsupported_dts_uhd_static_update"sv;
                if (const auto code = f.update(first, gain_present, 6)) gain = dts::uhd_gain(*code);
                if (!hoa && !bed) positions(f, first);
                // Table 7-32 passes the object-start *frame* flag for
                // every updated tick, even the second one in the first AU.
                if (rem_inputs && (start || f.read(1))) {
                    auto matrix = std::make_shared<DtsUhdRem>();
                    dts::read_rem(f.bits, rem_inputs, bool(bed), *matrix);
                    rem = std::move(matrix);
                }
            }
            if (!emit) continue;
            if (rem_inputs) track->periods.push_back(rem);
            if (gains) {
                gains->push_back(gain);
                continue;
            }
            for (unsigned i = 0; i < sources.size(); ++i) {
                if (base + i == out.sources.size()) {
                    const auto waveform = multipoint ? first_waveform : first_waveform + i;
                    auto& source = out.sources.emplace_back(DtsUhdSource{id, i, chunk, waveform, active});
                    source.registration_offset = offset;
                    source.rem = point_mixes;
                    source.controls = controls;
                    source.points.reserve(out.duration_ticks / 512);
                    // A scene element spans the entire AU. Earlier ticks
                    // have zero target gain at the first known direction.
                    if (offset) {
                        for (const auto& earlier : out.sources[base].points) {
                            if (earlier.tick_offset == offset) break;
                            auto silent = sources[i].point;
                            silent.tick_offset = earlier.tick_offset;
                            silent.gain = earlier.gain;
                            silent.active = false;
                            source.points.push_back(silent);
                        }
                    }
                }
                auto point = sources[i].point;
                point.tick_offset = offset;
                point.gain = gain;
                out.sources[base + i].points.push_back(point);
            }
        }
        if (!inherited) {
            if ((!hoa && !bed) || rem_inputs) {
                if (const auto code = f.update(start, smoothing_present, 5)) smoothing = *code;
            }
            if (f.read(1) && !f.bits.skip(f.variable({7, 9, 11, 13}) + 1)) throw truncated;
        }
        if (track) track->smoothing_code = smoothing;
        for (auto i = base; i < out.sources.size(); ++i) out.sources[i].smoothing_code = smoothing;
    }
};

// §§7.8.8–9. A group has no waveform or renderer header. The list and
// its default mask persist independently between updates.
struct Group {
    bool fixed{}, active{};
    std::vector<unsigned> members;
    std::bitset<256> local_static; // Earlier static definitions known to share the group chunk.
    std::uint32_t mask{};

    void read(Fields& f) {
        const bool start = members.empty();
        if (start) fixed = f.read(1) != 0;
        active = f.read(1) != 0;
        const bool replace = start || f.read(1);
        if (replace) {
            const auto count = f.variable({1, 3, 3, 4}) + 1;
            if (count > 32) throw "invalid_dts_uhd_group_size"sv;
            members.resize(count);
            for (auto& member : members) member = f.id();
        }
        if (replace || f.read(1)) mask = f.read(static_cast<unsigned>(members.size()));
        if (f.read(1) && !f.bits.skip(f.variable({5, 7, 9, 11}) + 1)) throw truncated;
    }
};

} // namespace

struct DtsUhdObjects::State {
    State(unsigned ticks, IndexWidth width, bool limits)
        : duration_ticks(ticks), index_width(width), interactive_limits(limits) {}

    unsigned duration_ticks;
    IndexWidth index_width;
    bool interactive_limits;
    // Only registered objects need prediction history. Ordered iteration
    // also preserves the ID order of omitted static definitions.
    std::map<unsigned, Object> objects;
    std::map<unsigned, Group> groups;
    std::vector<unsigned> group_order;
    bool partitioned{};
    std::bitset<256> explicit_active, fixed_basic, fixed_extended;
    std::vector<dts::BasicWaveforms> basic_inputs;
    std::optional<DtsUhdScaleCodes> presentation_scale;
    std::optional<DtsUhdStudio> studio;

    bool fixed(unsigned id) const {
        const auto is_fixed = [id](const auto& entries) {
            const auto it = entries.find(id);
            return it != entries.end() && it->second.fixed;
        };
        return id < group_start ? is_fixed(objects) : is_fixed(groups);
    }

    void order_groups(std::vector<unsigned> packed, const std::bitset<256>& listed,
                      std::array<unsigned, 256>& location, bool has_chunk) {
        bool inherited = false;
        for (auto id : group_order) {
            if (listed[id]) continue;
            if (fixed(id)) inherited = true;
            else {
                if (!has_chunk) throw "missing_dts_uhd_object_metadata"sv;
                groups.erase(id);
            }
        }
        if (!inherited && !partitioned) {
            group_order = std::move(packed);
            return;
        }

        // §7.3.2. An omitted parent can connect two otherwise independent
        // branches. All transmitted members of a connected hierarchy must
        // reside in the same chunk, including indirect descendants.
        std::array<unsigned, 256> parent{};
        const auto root = [&](unsigned id) {
            while (parent[id]) id = parent[id];
            return id;
        };
        const auto connect = [&](unsigned id, unsigned member) {
            const auto head = root(id), other = root(member);
            if (other == head) return;
            if (location[head] && location[other] && location[head] != location[other])
                throw "invalid_dts_uhd_group_reference"sv;
            if (location[other]) location[head] = location[other];
            parent[other] = head;
        };

        // The old order supplies priority for inherited masks. Current
        // within-chunk order and children-before-parent take precedence.
        // There are at most 32 groups and each is visited once.
        std::array<unsigned, 256 - group_start> before{};
        for (std::size_t i = 1; i < packed.size(); ++i)
            if (location[packed[i - 1]] == location[packed[i]]) before[packed[i] - group_start] = packed[i - 1];
        std::bitset<256> visiting, done;
        std::vector<unsigned> ordered;
        const auto visit = [&](const auto& self, unsigned id) -> void {
            if (done[id]) return;
            const auto it = groups.find(id);
            if (visiting[id] || it == groups.end()) throw "invalid_dts_uhd_group_reference"sv;
            const auto& group = it->second;
            visiting.set(id);
            if (auto prior = before[id - group_start]) self(self, prior);
            for (auto member : group.members) {
                if (member >= group_start) self(self, member);
                connect(id, member);
            }
            ordered.push_back(id);
            done.set(id);
        };
        for (auto id : group_order)
            if (listed[id] || fixed(id)) visit(visit, id);
        for (auto id : packed) visit(visit, id);
        group_order = std::move(ordered);
    }

    void resolve(const std::bitset<256>* selection, DtsUhdObjectFrame& result, bool emit) {
        if (group_order.empty() && !selection) return;

        // §7.8.11.1: an object named by any group ignores its standalone
        // default. Resolve into a per-frame copy so that a later membership
        // change can reveal that default again.
        std::bitset<256> available, active;
        for (const auto& [id, object] : objects) {
            available.set(id);
            active.set(id, object.active);
        }
        for (auto id : group_order) {
            const auto& group = groups.at(id);
            for (auto member : group.members) {
                if (!available[member]) throw "invalid_dts_uhd_group_reference"sv;
                if (member < group_start) active.reset(member);
            }
            active.set(id, group.active);
            available.set(id);
        }

        // Tables 6-7, 7-2: an explicit list replaces all defaults before
        // expansion. ID lookup also covers inherited static entries when
        // a predictive frame omits or reorders them.
        if (!emit) return;
        if (selection) active = *selection;

        // Table 7-3: evaluate parents before children. The first encoded
        // reference takes the low bit. Both true and false overwrite.
        for (auto it = group_order.rbegin(); it != group_order.rend(); ++it) {
            if (!active[*it]) continue;
            const auto& group = groups.at(*it);
            for (unsigned bit = 0; bit < group.members.size(); ++bit)
                active.set(group.members[bit], (group.mask >> bit) & 1U);
        }
        for (auto& source : result.sources) source.active = active[source.object_id];
        for (auto& field : result.hoa) field.active = active[field.object_id];
        for (auto& bed : result.beds) bed.active = active[bed.object_id];
        result.groups.reserve(group_order.size());
        for (auto id : group_order) {
            const auto& group = groups.at(id);
            result.groups.push_back({id, group.fixed, group.active, active[id], group.mask, group.members});
        }
    }

    // Tables 7-7 and 7-8. Even a 4673-packet block needs at most 417
    // meaningful bits: 16 extended sets and three explicit DRC profiles.
    // The declared packet length still governs the start of the object body.
    DtsUhdStaticMetadata ld;
    static constexpr unsigned prefix_bits = 5 + 16 * 15 + 1 + 3 * (1 + 4 + 15 + 1 + 6 * 6);
    std::array<std::uint8_t, (prefix_bits + 7) / 8> prefix{};

    void start_static(Fields& f, bool first, const State* previous) {
        const bool present = f.read(1);
        const unsigned count = present ? f.variable({0, 6, 9, 12}) + 1 : 0;
        const unsigned size = present ? f.variable({5, 7, 9, 11}) + 3 : 0;
        const bool update = present && (count == 1 || f.read(1));
        if (!first) {
            if (count != ld.packet_count || size != ld.packet_bytes || update != ld.update)
                throw "unsupported_dts_uhd_conflicting_static_metadata"sv;
            return;
        }
        if (!present) return;
        if (!update && previous && previous->ld.complete) {
            ld = previous->ld;
            ld.reused = true;
            ld.packets_received = 0;
        }
        ld.packet_count = count;
        ld.packet_bytes = size;
        ld.update = update;
    }

    void append_static(Fields& packet) {
        const auto offset = ld.packets_received++ * ld.packet_bytes;
        if (ld.reused) return;
        const auto end = std::min<std::size_t>(prefix.size(), offset + ld.packet_bytes);
        for (std::size_t i = offset; i < end; ++i) prefix[i] = static_cast<std::uint8_t>(packet.read(8));
        ld.complete = ld.packets_received == ld.packet_count;
        if (ld.packets_received == 1 || ld.complete) {
            ld.measurements.clear();
            dts::read_static_parameters(std::span(prefix).first(end), ld, !ld.complete);
        }
    }

    // Process one packet per AP and frame before any object-body retries.
    // Repeated headers in split chunks must describe the same packet.
    void headers(std::span<dts::ObjectChunk> chunks, bool sync, bool selectable, const State* previous) {
        if (!sync && ld.packets_received == ld.packet_count) return;
        std::optional<Fields> packet;
        for (auto& chunk : chunks) {
            const bool first = &chunk == chunks.data();
            Fields f{chunk.body};
            if (sync && selectable) {
                DtsUhdScaleCodes codes{};
                for (auto& code : codes)
                    if (f.read(1)) code = f.read(5);
                if (!first && codes != presentation_scale.value_or(DtsUhdScaleCodes{}))
                    throw "unsupported_dts_uhd_conflicting_scales"sv;
                if (std::ranges::any_of(codes, [](auto code) { return code.has_value(); }))
                    presentation_scale = codes;
                start_static(f, first, previous);
            }
            if (ld.packets_received < ld.packet_count) {
                auto candidate = f;
                if (!f.bits.skip(ld.packet_bytes * 8)) throw "short_dts_uhd_static_packet"sv;
                if (packet) {
                    auto reference = *packet;
                    for (unsigned i = 0; i < ld.packet_bytes; ++i)
                        if (candidate.read(8) != reference.read(8))
                            throw "unsupported_dts_uhd_conflicting_static_metadata"sv;
                } else packet = candidate;
            }
            if (sync) read_studio(f, first);
            chunk.body = f.bits;
        }
        if (packet) append_static(*packet);
        else if (ld.packets_received < ld.packet_count) throw "missing_dts_uhd_static_packet"sv;
    }

    void read_studio(Fields& f, bool first) {
        // Table 7-16. The studio flag applies to every general-mix
        // presentation, including a nonselectable dependency.
        const bool present = f.read(1);
        DtsUhdStudio reference;
        if (present) {
            reference.radius_m = static_cast<std::uint8_t>(3 + f.read(4));
            reference.horizontal_angle_deg = static_cast<std::uint8_t>(30 + 10 * f.read(4));
            reference.aspect_ratio = static_cast<std::uint8_t>(f.read(3));
            if (reference.aspect_ratio > 3) throw "unsupported_dts_uhd_studio_aspect_ratio"sv;
        }
        if (!first && reference != studio.value_or(DtsUhdStudio{}))
            throw "unsupported_dts_uhd_conflicting_studios"sv;
        if (present) studio = reference;
    }

    // Table 7-22 fixes the input range on the first appearance. Read the
    // bounded definition independently, without updating the extended
    // predictor. An unsupported basic record cannot claim unused inputs.
    void observe_basic(unsigned id, Fields body) {
        if (std::ranges::find(basic_inputs, id, &dts::BasicWaveforms::id) != basic_inputs.end()) return;
        auto& input = basic_inputs.emplace_back(dts::BasicWaveforms{id});
        try {
            Object object;
            DtsUhdObjectFrame ignored{.duration_ticks = duration_ticks};
            object.append(id, body, false, ignored, false);
            if (body.bits.remaining_bits()) return;
            if (object.fixed) fixed_basic.set(id);
            input.chunk = object.chunk;
            input.first = object.first_waveform;
            input.count = object.bed ? static_cast<unsigned>(object.bed->layout.size())
                        : object.hoa ? object.hoa->waveform_count
                        : object.multipoint ? 1u : static_cast<unsigned>(object.sources.size());
        } catch (std::string_view) {
            // Table 7-18 permits the extended renderer to skip this body.
        }
    }

    DtsUhdObjectFrame decode(Fields& f, std::span<const dts::ObjectChunk> chunks,
                             std::optional<std::uint32_t> mask,
                             const std::bitset<256>& selected, bool emit) {
        DtsUhdObjectFrame result{.duration_ticks = duration_ticks};
        const auto inherited_basic = fixed_basic;
        std::bitset<256> seen, basic = inherited_basic, basic_only, requested = selected;
        std::array<unsigned, 256> location{};
        std::vector<unsigned> packed;
        partitioned |= chunks.size() > 1;
        unsigned block{};
        for (const auto& chunk : chunks) {
            ++block;
            f.bits = chunk.body;
            if (chunk.directory_only) continue;
            std::bitset<256> local, fixed_here;
            const auto ids = chunk.packed();
            for (unsigned i = 0; i < ids.size(); ++i) {
                const auto id = ids[i];
                if (id < group_start) {
                    // Tables 7-18/19. A common record occupies both renderer
                    // slots. Only the extended path owns a predictor here.
                    const bool common = f.read(1);
                    const bool extended_only = !common && f.read(1);
                    if (!extended_only) {
                        if (basic[id]) throw "duplicate_dts_uhd_object"sv;
                        basic.set(id);
                    }
                    std::optional<BitReader> next;
                    if (!common) {
                        const auto size = f.variable({8, 10, 12, 14}) + 1;
                        next = f.bits;
                        if (!next->skip(size) || !f.bits.limit(size)) throw truncated;
                        if (!extended_only) {
                            basic_only.set(id);
                            if (mask && i < 32 && ((*mask >> i) & 1u)) requested.set(id);
                            observe_basic(id, f);
                            f.bits = *next;
                            continue;
                        }
                    }
                    auto& object = objects[id];
                    if (seen[id] || object.fixed) throw "duplicate_dts_uhd_object"sv;
                    object.append(id, f, false, result, emit);
                    if (next) {
                        if (f.bits.remaining_bits()) throw "invalid_dts_uhd_renderer_size"sv;
                        f.bits = *next;
                    }
                    if (object.fixed) {
                        fixed_here.set(id);
                        fixed_extended.set(id);
                        if (common) fixed_basic.set(id);
                    }
                } else {
                    if (seen[id]) throw "duplicate_dts_uhd_object"sv;
                    auto& group = groups[id];
                    if (group.fixed) throw "duplicate_dts_uhd_object"sv;
                    group.read(f);
                    // §7.3.2 requires a preceding member in this chunk.
                    // For an omitted static member keep the prior association,
                    // never infer it from a chunk's position in the frame.
                    for (auto member : group.members) {
                        if (local[member]) continue;
                        if (seen[member] || !fixed(member)) throw "invalid_dts_uhd_group_reference"sv;
                        if (partitioned && !group.local_static[member])
                            throw "unsupported_dts_uhd_group_partition"sv;
                        group.local_static.set(member);
                    }
                    group.local_static |= fixed_here;
                    if (group.fixed) fixed_here.set(id);
                    packed.push_back(id);
                }
                // Table 7-2 uses the original packed position. A skipped
                // basic record cannot update the extended object's activity.
                if (mask) explicit_active.set(id, i < 32 && ((*mask >> i) & 1u));
                location[id] = block;
                local.set(id);
                seen.set(id);
            }
            // §6.3.7 permits reserved fields before the chunk boundary.
        }
        // §7.8.7. Either renderer can have a static record. Keep the
        // other renderer's inputs only for its own lifetime.
        std::erase_if(basic_inputs, [&](const auto& input) {
            return !basic_only[input.id] && !inherited_basic[input.id];
        });
        const auto unmatched = basic_only & ~seen & ~fixed_extended;
        if ((unmatched & requested).any() || (unmatched.any() && selected.none() && !mask))
            throw "unsupported_dts_uhd_renderer_type"sv;
        // Resolve inheritance and retire missing dynamic IDs only once
        // for the complete AP, independently of the physical chunk order.
        const bool has_chunk = !chunks.empty();
        for (auto it = objects.begin(); it != objects.end();) {
            auto& [id, object] = *it;
            if (!seen[id] && !object.fixed) {
                if (!has_chunk) throw "missing_dts_uhd_object_metadata"sv;
                it = objects.erase(it);
                continue;
            }
            if (!seen[id] && emit) object.append(id, f, true, result, true);
            ++it;
        }
        const auto* selection = selected.any() ? &selected : mask ? &explicit_active : nullptr;
        if (!group_order.empty() || !packed.empty()) order_groups(std::move(packed), seen, location, has_chunk);
        resolve(selection, result, emit);
        result.index_width = index_width = f.index_width;
        result.presentation_scale = presentation_scale;
        if (emit && studio) result.studios.push_back(*studio);
        if (emit && ld.packet_count) result.static_metadata.push_back(ld);
        return result;
    }
};

std::span<const dts::BasicWaveforms> DtsUhdObjects::basic_waveforms() const noexcept {
    if (!state_) return {};
    return state_->basic_inputs;
}

DtsUhdObjects::DtsUhdObjects() = default;
DtsUhdObjects::DtsUhdObjects(std::bitset<256> selected, DtsUhdIndexWidth width, DtsUhdNewPoints new_points)
    : selected_(selected), width_(width), new_points_(new_points) {}
DtsUhdObjects::DtsUhdObjects(const DtsUhdObjects& other)
    : selected_(other.selected_), skipped_(other.skipped_), width_(other.width_), new_points_(other.new_points_),
      state_(other.state_ ? std::make_unique<State>(*other.state_) : nullptr) {}
DtsUhdObjects::~DtsUhdObjects() = default;
DtsUhdObjects::DtsUhdObjects(DtsUhdObjects&&) noexcept = default;
DtsUhdObjects& DtsUhdObjects::operator=(DtsUhdObjects&&) noexcept = default;

void DtsUhdObjects::reset() noexcept { state_.reset(); skipped_.reset(); }

DtsUhdObjectFrame DtsUhdObjects::parse(std::span<const std::uint8_t> metadata,
                                       bool sync_frame, unsigned duration_ticks, bool interactive_limits) {
    dts::ObjectChunk chunk;
    if (!metadata.empty()) {
        BitReader bits(metadata);
        unsigned index;
        auto error = dts::object_header(bits, index);
        if (error.empty()) error = index ? "invalid_dts_uhd_presentation_index" : chunk.unpack(bits);
        if (!error.empty()) {
            reset();
            return {.error = error};
        }
    }
    return parse_chunks(std::span(&chunk, chunk.count ? 1 : 0), sync_frame, duration_ticks, true, std::nullopt,
                        true, interactive_limits);
}

DtsUhdObjectFrame DtsUhdObjects::parse_chunks(std::span<dts::ObjectChunk> chunks, bool sync, unsigned ticks,
                                              bool selectable, std::optional<std::uint32_t> mask, bool emit,
                                              bool interactive_limits) try {
    if (sync) {
        auto previous = std::move(state_);
        skipped_.reset();
        if (!ticks || ticks > 4096 || ticks % 512) throw "unsupported_dts_uhd_object_timing"sv;
        if (chunks.empty()) throw truncated;
        state_ = std::make_unique<State>(ticks, width_, interactive_limits);
        state_->headers(chunks, true, selectable, previous.get());
    } else {
        if (!state_) throw "dts_uhd_object_sync_required"sv;
        if (ticks != state_->duration_ticks) throw "invalid_dts_uhd_object_timing"sv;
        state_->headers(chunks, false, selectable, nullptr);
    }
    const auto decode = [&] { return decode_chunks(chunks, mask, emit); };
    if (selected_.none() || !emit || (chunks.size() <= 1 && !state_->partitioned))
        return decode();

    // Table 6-7 selects whole chunks. Include group dependencies in
    // reverse packing order. Static groups and their members persist
    // through the sync interval even when inactive (§7.8.7).
    auto needed = selected_;
    for (auto id : std::views::reverse(state_->group_order)) {
        const auto& group = state_->groups.at(id);
        if (needed[id] || group.fixed)
            for (auto member : group.members) needed.set(member);
    }
    // Only the record headers distinguish a renderer pair from a duplicate.
    // Keep both records on a selection retry, even across two chunks.
    std::bitset<256> listed, optional;
    for (const auto& chunk : chunks) {
        for (auto id : chunk.packed()) {
            if (listed[id]) needed.set(id);
            listed.set(id);
        }
    }
    for (auto& chunk : chunks) {
        std::bitset<256> ids;
        for (auto id : chunk.packed()) ids.set(id);
        if ((ids & skipped_).any()) {
            if ((ids & needed).any()) throw "unsupported_dts_uhd_object_history"sv;
            chunk.directory_only = true;
            skipped_ |= ids;
        } else if ((ids & needed).none()) {
            optional |= ids;
        }
    }
    // Prefer retaining the complete predictor for later registrations.
    // If a disjoint payload uses unsupported syntax, retry only the selected
    // chunks. Every scale header, ID list and checksum still participates.
    if (optional.none()) return decode();
    auto prior = std::make_unique<State>(*state_);
    auto result = decode();
    if (result || !result.error.starts_with("unsupported_")) return result;
    state_ = std::move(prior);
    for (auto& chunk : chunks)
        if (optional[chunk.ids.front()]) chunk.directory_only = true;
    skipped_ |= optional;
    return decode();
} catch (std::string_view error) {
    reset();
    return {.error = error};
}

DtsUhdObjectFrame DtsUhdObjects::decode_chunks(std::span<const dts::ObjectChunk> chunks,
                                               std::optional<std::uint32_t> mask, bool emit) try {
    auto next = std::move(state_);

    // A width retry must start before *any* of the AP's chunks mutate
    // prediction state, even if the first type 7 update is in the last one.
    const bool automatic = next->index_width == IndexWidth::automatic;
    std::unique_ptr<State> prior;
    if (automatic) {
        const auto may_index = [&](unsigned id) {
            if (id >= group_start) return false;
            const auto it = next->objects.find(id);
            return it == next->objects.end() || it->second.multipoint;
        };
        for (const auto& chunk : chunks) {
            if (!chunk.directory_only && std::ranges::any_of(chunk.packed(), may_index)) {
                prior = std::make_unique<State>(*next);
                break;
            }
        }
    }
    const auto attempt = [&](State& state, Fields& fields) -> DtsUhdObjectFrame {
        try {
            return state.decode(fields, chunks, mask, selected_, emit);
        } catch (std::string_view error) {
            // Unsupported syntax is not evidence against a width convention.
            if (error.starts_with("unsupported_")) throw;
            return {.error = error};
        }
    };
    Fields narrow{BitReader({}), next->index_width, new_points_, next->interactive_limits};
    auto result = attempt(*next, narrow);
    if (automatic && narrow.index_width != IndexWidth::automatic) {
        Fields wide{BitReader({}), IndexWidth::count, new_points_, prior->interactive_limits};
        auto other = attempt(*prior, wide);
        if (result && other) return {.error = "unsupported_dts_uhd_source_index_width"};
        if (other) {
            next = std::move(prior);
            result = std::move(other);
        }
    }
    if (result) state_ = std::move(next);
    return result;
} catch (std::string_view error) {
    return {.error = error};
}

} // namespace ooa
