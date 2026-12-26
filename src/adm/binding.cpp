// SPDX-License-Identifier: Apache-2.0
#include "binding.hpp"
#include "../adm_screen.hpp"
#include "matrix.hpp"

#include <adm/document.hpp>
#include <adm/elements.hpp>

#include <algorithm>
#include <array>
#include <boost/charconv/detail/fast_float/fast_float.hpp>
#include <cmath>
#include <set>

namespace ooa::adm_detail {

BindingError::BindingError(BindingErrorKind cause, std::string path, XmlLocation where, std::string detail)
    : std::runtime_error(path + ": " + detail), kind(cause), path(std::move(path)), where(where) {}

namespace {
std::string_view trimmed(std::string_view value) {
    constexpr std::string_view whitespace = " \t\r\n";
    const auto begin = value.find_first_not_of(whitespace);
    if (begin == value.npos)
        return {};
    return value.substr(begin, value.find_last_not_of(whitespace) - begin + 1);
}
} // namespace

std::optional<double> xml_number(std::string_view value) {
    value = trimmed(value);
    if (value.empty())
        return {};
    if (value.starts_with('+')) {
        value.remove_prefix(1);
        if (value.starts_with('-'))
            return {};
    }
    double result{};
    // Boost 1.92 ships the header-only parser. Floating std::from_chars needs macOS 26.
    const auto [end, error] = boost::charconv::detail::fast_float::from_chars(
        value.data(), value.data() + value.size(), result);
    if (error != std::errc{} || end != value.data() + value.size() || !std::isfinite(result))
        return {};
    return result;
}

std::optional<double> linear_gain(std::string_view value, std::string_view unit) {
    if (unit == "linear")
        return xml_number(value);
    if (unit != "dB")
        return {};
    // BS.2076-3 §12 defines negative infinity in dB as silence.
    value = trimmed(value);
    if (value == "-inf" || value == "-INF")
        return 0.;
    if (const auto number = xml_number(value)) {
        const auto gain = std::pow(10., *number / 20.);
        if (std::isfinite(gain))
            return gain;
    }
    return {};
}

namespace {
using Kind = BindingErrorKind;
using Bounds = std::vector<ObjectBound>;
constexpr auto silence_uid = "ATU_00000000";

template <class E> std::string id_of(const std::shared_ptr<E>& element) {
    return adm::formatId(element->template get<typename E::id_type>());
}

std::uint64_t frames_ceil(const ExactSeconds& time, std::uint32_t rate, const std::string& path,
                          XmlLocation where) {
    auto scaled = time * ExactSeconds(rate);
    boost::multiprecision::cpp_int frames =
        (scaled.numerator() + scaled.denominator() - 1) / scaled.denominator();
    if (time < ExactSeconds{} || frames > std::numeric_limits<std::int64_t>::max())
        throw BindingError(Kind::invalid, path, where, "sample boundary outside the scene timeline");
    return frames.convert_to<std::uint64_t>();
}

struct Selection {
    std::optional<PathOccurrence> content;
    std::vector<PathOccurrence> objects;
    Bounds ancestors;
    std::string path;
    ExactSeconds origin;
    std::optional<ExactSeconds> duration;
    double gain{1.};
    ObjectOffset offset;
};

struct PositionControls {
    struct Axis {
        std::string_view name;
        double ObjectOffset::*member;
        AdmParameter parameter;
    };
    static constexpr Axis axes[] = {
        {"azimuth", &ObjectOffset::azimuth, AdmParameter::azimuth}, {"elevation", &ObjectOffset::elevation, AdmParameter::elevation},
        {"distance", &ObjectOffset::distance, AdmParameter::distance}, {"X", &ObjectOffset::x, AdmParameter::x}, {"Y", &ObjectOffset::y, AdmParameter::y},
        {"Z", &ObjectOffset::z, AdmParameter::z}};
    struct Coordinate {
        std::optional<double> offset, lo, hi;
    };
    std::array<Coordinate, std::size(axes)> values{};

    void read(const SourceProperty& field, const std::string& path, const std::string& axis,
              std::string_view bound = {}) {
        const auto value = xml_number(field.value);
        const auto found = std::ranges::find(axes, axis, &Axis::name);
        if (!value || found == std::end(axes))
            throw BindingError(Kind::invalid, path + "." + field.local_name, field.where,
                               "expected a position coordinate and finite value");
        auto& coordinate = values[static_cast<std::size_t>(found - axes)];
        if (field.local_name == "positionOffset") {
            if (coordinate.offset)
                throw BindingError(Kind::invalid, path + ".positionOffset", field.where,
                                   "duplicate offset on " + axis);
            coordinate.offset = *value;
            return;
        }
        auto& limit = bound == "min" ? coordinate.lo : coordinate.hi;
        if ((bound != "min" && bound != "max") || limit)
            throw BindingError(Kind::invalid, path + ".positionInteractionRange", field.where,
                               "invalid or duplicate bound on " + axis);
        limit = *value;
        if (coordinate.lo && coordinate.hi && *coordinate.lo > *coordinate.hi)
            throw BindingError(Kind::invalid, path + ".positionInteractionRange", field.where,
                               "reversed bounds on " + axis);
    }
};

// The values an active alternativeValueSet gives its object (BS.2076
// section 5.6.5): each one it states replaces the object's own. libadm
// keeps none of them, so they come from the recorded source properties.
struct Alternative {
    std::optional<double> gain; // Linear.
    std::optional<bool> mute;
    bool head_locked_replaced{};
    PositionControls position;
    bool interaction{}, gain_interact{}, position_interact{}, on_off{};
    std::optional<double> gain_min, gain_max;
};

// BS.2076-3 Table A1-25 uses sub-elements. libadm reads these
// values as attributes, so read both spellings from the source projection.
bool hoa_parameter(HoaPackParameters& pack, const SourceProperty& p, const std::string& path) {
    const auto& name = p.local_name;
    const auto set = [&](auto& parameter, const auto& value) {
        if (parameter)
            throw BindingError(Kind::invalid, path + "." + name, p.where, "duplicate HOA pack parameter");
        parameter = value;
    };
    if (name == "normalization") {
        const auto value = trimmed(p.value);
        if (value != "SN3D" && value != "N3D" && value != "FuMa")
            throw BindingError(Kind::unsupported, path + "." + name, p.where, "unsupported HOA normalization");
        set(pack.normalization, value);
    } else if (name == "nfcRefDist") {
        const auto value = xml_number(p.value);
        if (!value || *value < 0)
            throw BindingError(Kind::invalid, path + "." + name, p.where, "invalid HOA reference distance");
        set(pack.nfc_ref_dist, *value);
    } else if (name == "screenRef") {
        const auto value = trimmed(p.value);
        if (value != "0" && value != "1")
            throw BindingError(Kind::invalid, path + "." + name, p.where, "expected a 0/1 flag");
        set(pack.screen_ref, value == "1");
    } else
        return false;
    return true;
}

// BS.2127-1 section 5.2.7.3 requires matching declarations along the path.
void inherit_hoa(HoaPackParameters& item, const HoaPackParameters& pack, const std::string& path,
                 XmlLocation where) {
    const auto inherit = [&](auto& target, const auto& value, const char* name) {
        if (value) {
            if (target && target != value)
                throw BindingError(Kind::unsupported, path + "." + name, where,
                                   "conflicting HOA pack parameters");
            target = value;
        }
    };
    inherit(item.normalization, pack.normalization, "normalization");
    inherit(item.nfc_ref_dist, pack.nfc_ref_dist, "nfcRefDist");
    inherit(item.screen_ref, pack.screen_ref, "screenRef");
}

class Compiler {
    BoundPresentation result;
    const ParsedDocument& doc;
    allocation::Budget budget;
    SerialEncoders* serial;
    const std::optional<AdmMatrixVariables>& variables;
    const AdmObjectControls& controls;
    bool matrix_fir;
    std::size_t max_time_digits;
    std::map<std::string, const ChnaEntry*> rows;
    std::map<std::string, std::vector<const SourceProperty*>> properties;
    // libadm synchronizes AT/AS backlinks. Preserve authored claims to detect
    // contradictions that synchronization can otherwise replace.
    std::map<std::string, std::vector<std::pair<std::string, XmlLocation>>> stream_claims;
    std::map<std::string, allocation::Pack> expanded;
    std::map<std::string, matrix::Pack> matrices;
    matrix::Associations associations;
    std::uint64_t mixed_signals{};
    std::map<std::string, std::size_t> channels;
    using Edges = std::vector<PathOccurrence>;
    std::map<std::string, std::map<std::string_view, Edges>> selected_edges;
    std::set<std::string> ignored;
    struct ActiveAvs {
        std::string referrer;
        SourceRef reference;
    };
    std::map<std::string, std::vector<ActiveAvs>> alternatives;
    struct Group {
        std::vector<std::string> members; // The default first.
        std::string chosen;
        bool requested{};
    };
    std::vector<Group> groups;
    std::map<std::string, std::size_t> group_of;
    std::set<std::size_t> reached_groups;
    std::set<std::string> visited_objects;
    std::vector<std::string> requested_objects;

    XmlLocation origin(const std::string& id) const {
        auto it = doc.elements.find(id);
        return it == doc.elements.end() ? XmlLocation{} : it->second.where;
    }
    void charge(const std::string& path, XmlLocation where, std::size_t n = 1) {
        budget.charge(path, where, n);
    }

    const Edges& edges(const std::string& id, std::string_view field) {
        auto [entry, fresh] = selected_edges.try_emplace(id);
        if (fresh) {
            const auto& e = doc.elements.at(id);
            charge(id, e.where, e.references.size());
            for (const auto& r : e.references)
                entry->second[r.field].push_back({r.id, 0, r.where});
            for (auto& [name, refs] : entry->second) {
                std::stable_sort(refs.begin(), refs.end(),
                                 [](const auto& a, const auto& b) { return a.id < b.id; });
                for (std::size_t i = 1; i < refs.size(); ++i)
                    if (refs[i - 1].id == refs[i].id)
                        refs[i].occurrence = refs[i - 1].occurrence + 1;
            }
        }
        return entry->second[field];
    }

    PositionControls preflight(const std::string& id, const std::string& path,
                               bool head_locked_replaced = false, HoaPackParameters* hoa = nullptr,
                               matrix::PackLinks* links = nullptr) {
        const auto it = properties.find(id);
        if (it == properties.end())
            return {};
        bool object = id.starts_with("AO_");
        std::set<std::string> gain_bounds;
        std::map<const SourceProperty*, std::string> offsets;
        struct PositionLimit {
            std::string axis, bound;
        };
        std::map<const SourceProperty*, PositionLimit> position_limits;
        for (const auto* field : it->second) {
            const auto& p = *field;
            charge(path, p.where);
            const auto& name = p.local_name;
            const SourceProperty* parent = p.parent_property ? &doc.properties[*p.parent_property] : nullptr;
            const auto* root = field;
            while (root->parent_property)
                root = &doc.properties[*root->parent_property];
            // The reference screen describes the mastering display. Every selected
            // block requesting screen-relative processing is gated by the timeline.
            if (id.starts_with("APR_") && p.path == "audioProgramme" && !root->attribute &&
                (root->local_name == "audioProgrammeReferenceScreen" ||
                 root->local_name == "authoringInformation"))
                continue;
            if (p.attribute && !parent) {
                if (object && p.path == "audioObject") {
                    if (name == "interact" || name == "dialogue" ||
                        (name == "importance" && xml_number(p.value) == 10) ||
                        (name == "disableDucking" && xml_number(p.value) == 0))
                        continue;
                }
                if (id.starts_with("AP_") && p.path == "audioPackFormat" && name == "importance" &&
                    xml_number(p.value) == 10)
                    continue;
                if (id.starts_with("APR_") && p.path == "audioProgramme" && name == "maxDuckingDepth" &&
                    xml_number(p.value) == 0)
                    continue;
            }
            if (id.starts_with("AP_") && p.path == "audioPackFormat" && !parent &&
                name == "absoluteDistance" && xml_number(p.value).value_or(0) < 0)
                continue;
            if (hoa && !parent && p.path == "audioPackFormat" && hoa_parameter(*hoa, p, path))
                continue;
            if (links && !parent && !p.attribute && p.path == "audioPackFormat" &&
                matrix::pack_reference(*links, doc, p, path))
                continue;
            if (object && p.path == "audioObject" && !root->attribute) {
                if (root->local_name == "positionOffset") {
                    if (field == root) {
                        offsets.try_emplace(root);
                        continue;
                    }
                    if (parent == root && p.attribute && name == "coordinate") {
                        offsets.at(root) = p.value;
                        continue;
                    }
                }
                if (field == root && name == "headLocked") {
                    const auto value = xml_number(p.value);
                    if (value == 0 || (head_locked_replaced && value == 1))
                        continue;
                }
                if (root->local_name == "audioObjectInteraction") {
                    if (field == root ||
                        (parent == root && p.attribute &&
                         (name == "onOffInteract" || name == "gainInteract" || name == "positionInteract")))
                        continue;
                    if (parent == root && !p.attribute && name == "gainInteractionRange")
                        continue;
                    if (parent == root && !p.attribute && name == "positionInteractionRange") {
                        position_limits.try_emplace(field);
                        continue;
                    }
                    if (parent && position_limits.contains(parent) && p.attribute) {
                        if (name == "bound") {
                            position_limits[parent].bound = p.value;
                            continue;
                        }
                        if (name == "coordinate") {
                            position_limits[parent].axis = p.value;
                            continue;
                        }
                    }
                    if (parent && parent->local_name == "gainInteractionRange" && p.attribute &&
                        parent->parent_property && &doc.properties[*parent->parent_property] == root) {
                        if (name == "gainUnit")
                            continue;
                        if (name == "bound") {
                            if (!gain_bounds.insert(p.value).second)
                                throw BindingError(Kind::invalid, path, p.where,
                                                   "duplicate gain interaction bound");
                            continue;
                        }
                    }
                }
            }
            throw BindingError(Kind::unsupported, path + "." + name, p.where,
                               "unsupported selected ADM property");
        }
        PositionControls position;
        for (const auto& [offset, axis] : offsets)
            position.read(*offset, path, axis);
        for (const auto& [field, coordinate] : position_limits)
            position.read(*field, path, coordinate.axis, coordinate.bound);
        return position;
    }

    Alternative alternative_values(const std::string& object, const std::string& avs, const std::string& path) {
        const auto& props = properties.at(avs);
        charge(path, origin(object), props.size());
        const auto index = [&](const SourceProperty* p) { return static_cast<std::size_t>(p - doc.properties.data()); };
        const auto children = [&](const SourceProperty* parent) {
            std::vector<const SourceProperty*> out;
            for (const auto* p : props)
                if (p->parent_property && *p->parent_property == index(parent))
                    out.push_back(p);
            return out;
        };
        const auto at = path + "." + avs;
        const auto fail = [&](Kind kind, const SourceProperty& p, const std::string& detail) {
            throw BindingError(kind, at + "." + p.local_name, p.where, detail);
        };
        const auto attribute = [&](const SourceProperty* parent, const char* name) -> std::optional<std::string> {
            for (const auto* a : children(parent))
                if (a->attribute && a->local_name == name)
                    return a->value;
            return std::nullopt;
        };
        Alternative out;
        const auto root = std::find_if(props.begin(), props.end(), [](const SourceProperty* p) {
            return !p->parent_property && !p->attribute && p->local_name == "alternativeValueSet";
        });
        if (root == props.end())
            return out;
        std::set<std::string> seen;
        for (const auto* p : children(*root)) {
            const auto& name = p->local_name;
            if (p->attribute) {
                if (name != "alternativeValueSetID")
                    fail(Kind::unsupported, *p, "unsupported alternativeValueSet attribute");
                continue;
            }
            if (name != "positionOffset" && name != "audioObjectLabel" && !seen.insert(name).second)
                fail(Kind::invalid, *p, "duplicate alternativeValueSet element");
            if (name == "gain") {
                for (const auto* a : children(p))
                    if (!a->attribute || a->local_name != "gainUnit")
                        fail(Kind::unsupported, *a, "unsupported gain attribute");
                out.gain = linear_gain(p->value, attribute(p, "gainUnit").value_or("linear"));
                if (!out.gain || *out.gain < 0)
                    fail(Kind::invalid, *p, "gain is not a nonnegative finite number");
            } else if (name == "mute") {
                const auto value = xml_number(p->value);
                if (value != 0 && value != 1)
                    fail(Kind::invalid, *p, "mute requires 0 or 1");
                out.mute = value == 1;
            } else if (name == "positionOffset") {
                for (const auto* a : children(p))
                    if (!a->attribute || a->local_name != "coordinate")
                        fail(Kind::unsupported, *a, "unsupported positionOffset property");
                out.position.read(*p, at, attribute(p, "coordinate").value_or(""));
            } else if (name == "headLocked") {
                out.head_locked_replaced = true;
                if (xml_number(p->value) != 0)
                    fail(Kind::unsupported, *p, "nonneutral " + name + " in an alternativeValueSet");
            } else if (name == "audioObjectInteraction") {
                out.interaction = true;
                const auto flag = [&](const char* key) {
                    const auto v = attribute(p, key).value_or("0");
                    if (v != "0" && v != "1") fail(Kind::invalid, *p, std::string(key) + " requires 0 or 1");
                    return v == "1";
                };
                out.gain_interact = flag("gainInteract");
                out.position_interact = flag("positionInteract");
                out.on_off = flag("onOffInteract");
                for (const auto* range : children(p)) {
                    if (!range->attribute && range->local_name == "positionInteractionRange") {
                        for (const auto* a : children(range))
                            if (!a->attribute || (a->local_name != "coordinate" && a->local_name != "bound"))
                                fail(Kind::unsupported, *a, "unsupported positionInteractionRange property");
                        out.position.read(*range, at, attribute(range, "coordinate").value_or(""),
                                          attribute(range, "bound").value_or(""));
                        continue;
                    }
                    if (range->attribute && (range->local_name == "onOffInteract" ||
                                             range->local_name == "gainInteract" ||
                                             range->local_name == "positionInteract"))
                        continue;
                    if (range->attribute || range->local_name != "gainInteractionRange")
                        fail(Kind::unsupported, *range, "unsupported audioObjectInteraction property");
                    for (const auto* a : children(range))
                        if (!a->attribute || (a->local_name != "bound" && a->local_name != "gainUnit"))
                            fail(Kind::unsupported, *a, "unsupported gainInteractionRange property");
                    const auto bound = attribute(range, "bound");
                    const auto value = linear_gain(range->value, attribute(range, "gainUnit").value_or("linear"));
                    if (!value || *value < 0 || (bound != "min" && bound != "max"))
                        fail(Kind::invalid, *range, "invalid gain interaction bound");
                    auto& limit = bound == "min" ? out.gain_min : out.gain_max;
                    if (limit) fail(Kind::invalid, *range, "duplicate gain interaction bound");
                    limit = *value;
                }
            } else if (name != "audioObjectLabel") {
                fail(Kind::unsupported, *p, "unsupported alternativeValueSet element");
            }
        }
        return out;
    }

    void apply_object_controls(Selection& selected, const Alternative& alternative, const PositionControls& position) {
        const auto& object = selected.objects.back();
        const auto& path = selected.path;
        const auto& id = object.id;
        const auto& avs = object.alternative;
        const auto obj = doc.definitions->lookup(adm::parseAudioObjectId(id));
        double gain = obj->get<adm::Gain>().asLinear();
        bool mute = obj->get<adm::Mute>().get();
        const bool enabled = obj->has<adm::Interact>() && obj->get<adm::Interact>().get();
        if (alternative.gain)
            gain = *alternative.gain;
        if (alternative.mute)
            mute = *alternative.mute;
        double lo = 0, hi = std::numeric_limits<double>::infinity();
        bool gain_interact = enabled, position_interact = enabled, on_off = false;
        bool bounded_gain = false, bounded_above = false;
        if (alternative.interaction) {
            // BS.2076-3 forbids it without interact=1; earlier versions ignore it then.
            if (!enabled && doc.explicit_version.value_or(0) >= 3)
                throw BindingError(Kind::invalid, path + "." + avs + ".audioObjectInteraction", origin(id),
                                   "interaction requires interact=1");
            position_interact = enabled && alternative.position_interact;
            gain_interact = enabled && alternative.gain_interact;
            on_off = enabled && alternative.on_off;
            lo = alternative.gain_min.value_or(0);
            hi = alternative.gain_max.value_or(hi);
            bounded_gain = alternative.gain_min || alternative.gain_max;
            bounded_above = alternative.gain_max.has_value();
        } else if (obj->has<adm::AudioObjectInteraction>()) {
            if (!enabled && doc.explicit_version.value_or(0) >= 3)
                throw BindingError(Kind::invalid, path + ".audioObjectInteraction", origin(id),
                                   "interaction requires interact=1");
            auto interaction = obj->get<adm::AudioObjectInteraction>();
            position_interact = enabled && interaction.has<adm::PositionInteract>() &&
                                interaction.get<adm::PositionInteract>().get();
            on_off = enabled && interaction.get<adm::OnOffInteract>().get();
            gain_interact = enabled && interaction.has<adm::GainInteract>() && interaction.get<adm::GainInteract>().get();
            if (gain_interact && interaction.has<adm::GainInteractionRange>()) {
                auto range = interaction.get<adm::GainInteractionRange>();
                bounded_gain = true;
                if (range.has<adm::GainInteractionMin>())
                    lo = range.get<adm::GainInteractionMin>().get().asLinear();
                if (range.has<adm::GainInteractionMax>())
                    hi = range.get<adm::GainInteractionMax>().get().asLinear();
                bounded_above = range.has<adm::GainInteractionMax>();
            }
        }
        // BS.2076-3 §§12–13. A user value replaces this object's initial
        // value, before clamping and composition with the rest of its path.
        const auto request = controls.find(id);
        const auto resolve = [&](AdmParameter key, double initial, double low, double high) {
            auto value = initial;
            if (request != controls.end())
                if (const auto it = request->second.find(key); it != request->second.end()) value = it->second;
            // An unbounded authored gain still has to satisfy the scene
            // profile. Do not silently turn a negative gain into silence.
            if (key != AdmParameter::gain || bounded_gain)
                value = std::clamp(value, low, high);
            result.interactions[avs.empty() ? id : avs][key] = {value, low, high};
            return value;
        };
        if (on_off) mute = resolve(AdmParameter::mute, mute, 0., 1.) != 0;
        if (gain_interact) {
            if (lo < 0 || !std::isfinite(lo) || hi < lo || (bounded_above && !std::isfinite(hi)))
                throw BindingError(Kind::invalid, path + ".gainInteractionRange", origin(id),
                                   "invalid gain bounds");
            gain = resolve(AdmParameter::gain, gain, lo, hi);
        }
        if (!std::isfinite(gain))
            throw BindingError(Kind::invalid, path + ".gain", origin(id),
                               "unrepresentable effective linear gain");
        if (gain < 0)
            throw BindingError(Kind::unsupported, path + ".gain", origin(id),
                               "negative effective gain outside the scene profile");
        selected.gain *= mute ? 0. : gain;
        if (!std::isfinite(selected.gain))
            throw BindingError(Kind::unsupported, path + ".gain", origin(id),
                               "effective gain along the object path exceeds double");

        // BS.2076-3 §§5.6.5, 13. Offsets override one coordinate at a time,
        // while audioObjectInteraction replaces the complete set of bounds.
        const auto& ranges = alternative.interaction ? alternative.position : position;
        const bool unconstrained = std::ranges::none_of(ranges.values, [](const auto& c) { return c.lo || c.hi; });
        for (std::size_t i = 0; i < position.values.size(); ++i) {
            const auto& axis = PositionControls::axes[i];
            const auto& base = position.values[i];
            const auto& av = alternative.position.values[i];
            const auto& range = ranges.values[i];
            auto value = av.offset.value_or(base.offset.value_or(0.));
            if (position_interact && (unconstrained || (range.lo && range.hi))) {
                constexpr auto inf = std::numeric_limits<double>::infinity();
                value = resolve(axis.parameter, value, range.lo.value_or(-inf), range.hi.value_or(inf));
            }
            auto& sum = selected.offset.*axis.member;
            sum += value;
            if (!std::isfinite(sum))
                throw BindingError(Kind::unsupported, path + ".positionOffset", origin(id),
                                   "effective offset exceeds double on " + std::string(axis.name));
        }
    }

    // libadm keeps no screen values, so the reference screen comes from the
    // programme's recorded source properties: aspectRatio, then one
    // screenCentrePosition and one screenWidth, both polar (azimuth and
    // elevation, distance defaulting to 1; width azimuth) or both Cartesian
    // (X, Y and Z; width X).
    std::optional<AdmScreen> reference_screen(const std::string& programme) {
        const auto found = properties.find(programme);
        if (found == properties.end())
            return std::nullopt;
        const auto path = programme + ".audioProgrammeReferenceScreen";
        // Document parsing admits at most one.
        const auto at = std::find_if(found->second.begin(), found->second.end(), [](const SourceProperty* p) {
            return p->path == "audioProgramme" && !p->attribute && !p->parent_property &&
                   p->local_name == "audioProgrammeReferenceScreen";
        });
        if (at == found->second.end())
            return std::nullopt;
        const auto* root = *at;
        const auto index = static_cast<std::size_t>(root - doc.properties.data());
        const auto child_of = [&](const SourceProperty& p, std::size_t parent) {
            return p.parent_property && *p.parent_property == parent;
        };
        std::optional<double> aspect;
        std::map<std::string, std::map<std::string, double>> parts;
        for (const auto* p : found->second) {
            if (!child_of(*p, index))
                continue;
            const auto value = xml_number(p->value);
            if (p->attribute && p->local_name == "aspectRatio" && value) {
                aspect = value;
                continue;
            }
            if (p->attribute || (p->local_name != "screenCentrePosition" && p->local_name != "screenWidth"))
                throw BindingError(Kind::invalid, path + "." + p->local_name, p->where,
                                   "unexpected or non-numeric reference screen field");
            if (!parts.try_emplace(p->local_name).second)
                throw BindingError(Kind::invalid, path + "." + p->local_name, p->where,
                                   "duplicate reference screen element");
            const auto part = static_cast<std::size_t>(p - doc.properties.data());
            for (const auto* a : found->second) {
                if (!child_of(*a, part))
                    continue;
                const auto number = xml_number(a->value);
                if (!a->attribute || !number)
                    throw BindingError(Kind::invalid, path + "." + p->local_name, a->where,
                                       "reference screen coordinates are numeric attributes");
                parts[p->local_name][a->local_name] = *number;
            }
        }
        const auto& centre = parts["screenCentrePosition"];
        const auto& width = parts["screenWidth"];
        // Exactly the required attributes and any of the optional ones.
        const auto keys = [](const std::map<std::string, double>& m, std::initializer_list<const char*> required,
                             std::initializer_list<const char*> optional) {
            std::size_t known = 0;
            for (const auto* k : required) {
                if (!m.contains(k))
                    return false;
                ++known;
            }
            for (const auto* k : optional)
                known += m.contains(k);
            return known == m.size();
        };
        std::optional<AdmScreen> screen;
        if (aspect && keys(centre, {"azimuth", "elevation"}, {"distance"}) && keys(width, {"azimuth"}, {}))
            screen = AdmPolarScreen{*aspect, centre.at("azimuth"), centre.at("elevation"),
                                    centre.contains("distance") ? centre.at("distance") : 1.0, width.at("azimuth")};
        else if (aspect && keys(centre, {"X", "Y", "Z"}, {}) && keys(width, {"X"}, {}))
            screen = AdmCartesianScreen{*aspect, centre.at("X"), centre.at("Y"), centre.at("Z"), width.at("X")};
        else
            throw BindingError(Kind::invalid, path, root->where,
                               "a reference screen needs aspectRatio and a polar or a Cartesian centre and width");
        if (!detail::adm_screen_valid(*screen))
            throw BindingError(Kind::invalid, path, root->where,
                               "reference screen outside the BS.2076 ranges or without edges");
        return screen;
    }

    allocation::Input resolve(const PathOccurrence& ref, const std::string& context) {
        const std::string path = context + "/" + ref.id;
        const auto row = rows.find(ref.id);
        if (row == rows.end())
            throw BindingError(Kind::missing_track, path, ref.where, "selected UID has no physical PCM track");
        const auto& track = *row->second;
        const XmlLocation where{0, 0, 0, track.row};
        if (track.track_ref == unassigned_track_format)
            throw BindingError(Kind::invalid, path, where, "selected UID names an unassigned CHNA track");
        if (!track.track_index || track.track_index > result.source.channels)
            throw BindingError(Kind::invalid, path, where, "physical track outside PCM channels");
        auto uid = doc.definitions->lookup(adm::parseAudioTrackUidId(ref.id));
        if ((uid->has<adm::SampleRate>() && uid->get<adm::SampleRate>().get() != result.source.sample_rate) ||
            (uid->has<adm::BitDepth>() && uid->get<adm::BitDepth>().get() != result.source.bits_per_sample &&
             uid->get<adm::BitDepth>().get() != result.source.signal_bits()))
            throw BindingError(Kind::invalid, path, where, "UID sample rate or bit depth differs from PCM");
        preflight(ref.id, path);
        const auto pack = uid->getReference<adm::AudioPackFormat>();
        if (!pack)
            throw BindingError(Kind::unsupported, path, where, "UID without an audioPackFormat binding");
        auto channel = uid->getReference<adm::AudioChannelFormat>();
        if (channel && !doc.axml.empty() && doc.explicit_version.value_or(0) < 2)
            throw BindingError(Kind::invalid, path, edges(ref.id, "audioChannelFormatIDRef").front().where,
                               "direct audioChannelFormatIDRef requires BS.2076-2 or newer in AXML");
        if (auto format = uid->getReference<adm::AudioTrackFormat>()) {
            const auto stream = format->getReference<adm::AudioStreamFormat>();
            if (!stream)
                throw BindingError(Kind::invalid, path, where, "track format lacks a stream");
            const auto at = id_of(format), as = id_of(stream);
            if (auto claims = stream_claims.find(at); claims != stream_claims.end())
                for (const auto& [expected, claim_origin] : claims->second)
                    if (expected != as)
                        throw BindingError(Kind::invalid, path + "/" + at, claim_origin,
                                           "inconsistent stream reference " + expected + " vs " + as);
            preflight(at, path + "/" + at);
            preflight(as, path + "/" + at + "/" + as);
            if (format->get<adm::FormatDescriptor>() != adm::FormatDefinition::PCM ||
                stream->get<adm::FormatDescriptor>() != adm::FormatDefinition::PCM)
                throw BindingError(Kind::unsupported, path + "/" + at + "/" + as, where,
                                   "track and stream must describe PCM");
            const auto track_id = format->get<adm::AudioTrackFormatId>();
            const auto stream_id = stream->get<adm::AudioStreamFormatId>();
            if (track_id.get<adm::TypeDescriptor>() != stream_id.get<adm::TypeDescriptor>() ||
                track_id.get<adm::AudioTrackFormatIdValue>().get() !=
                    stream_id.get<adm::AudioStreamFormatIdValue>().get())
                throw BindingError(Kind::invalid, path + "/" + at + "/" + as, origin(at),
                                   "encoded track ID disagrees with its stream ID");
            if (track_id.get<adm::AudioTrackFormatIdCounter>().get() != 1 ||
                stream->getAudioTrackFormatReferences().size() != 1)
                throw BindingError(Kind::invalid, path + "/" + at + "/" + as, origin(at),
                                   "PCM stream requires a single track format with counter 01");
            channel = stream->getReference<adm::AudioChannelFormat>();
            if (stream->getReference<adm::AudioPackFormat>())
                throw BindingError(Kind::unsupported, path + "/" + as, where, "pack-based stream");
        }
        if (!channel)
            throw BindingError(Kind::invalid, path, where, "UID has no resolved channel");
        return {ref.id, id_of(channel), id_of(pack)};
    }

    const allocation::Pack& expand(const std::string& root, const std::string& context) {
        auto [entry, inserted] = expanded.try_emplace(root);
        if (!inserted)
            return entry->second;
        std::map<std::string, std::pair<std::string, XmlLocation>> visited;
        std::vector<std::string> chain;
        const auto walk = [&](auto&& self, const std::string& id, const std::string& path,
                              XmlLocation where) -> void {
            charge(path, where);
            if (auto [it, new_id] = visited.emplace(id, std::pair{path, where}); !new_id)
                throw BindingError(Kind::invalid, path, where,
                                   "duplicate pack/channel route; first at " + it->second.first +
                                       " (XML byte " + std::to_string(it->second.second.byte) + ")");
            if (id.substr(3, 4) != root.substr(3, 4))
                throw BindingError(Kind::invalid, path, where, "inconsistent pack/channel type ancestry");
            if (id.starts_with("AC_")) {
                charge(path, where, chain.size());
                entry->second.push_back({chain, id});
                return;
            }
            chain.push_back(id);
            if (auto it = doc.elements.find(id); it != doc.elements.end()) {
                // ADM lists each pack's own channels first, then its ordered child packs.
                for (auto field : {"audioChannelFormatIDRef", "audioPackFormatIDRef"})
                    for (const auto& r : it->second.references)
                        if (r.field == field)
                            self(self, r.id, path + "/" + r.id, r.where);
            } else {
                auto pack = doc.definitions->lookup(adm::parseAudioPackFormatId(id));
                for (const auto& c : pack->getReferences<adm::AudioChannelFormat>()) {
                    auto child = id_of(c);
                    self(self, child, path + "/" + child, where);
                }
                for (const auto& p : pack->getReferences<adm::AudioPackFormat>()) {
                    auto child = id_of(p);
                    self(self, child, path + "/" + child, where);
                }
            }
            chain.pop_back();
        };
        walk(walk, root, context + "/" + root, origin(root));
        return entry->second;
    }

    std::set<std::string> possible_roots(const std::vector<allocation::Input>& inputs,
                                         const std::string& path) {
        std::map<std::string, std::vector<std::string>> parents;
        for (const auto& pack : doc.definitions->getElements<adm::AudioPackFormat>()) {
            for (const auto& child : pack->getReferences<adm::AudioPackFormat>()) {
                charge(path, {});
                parents[id_of(child)].push_back(id_of(pack));
            }
        }
        std::set<std::string> candidates;
        std::vector<std::string> pending;
        for (const auto& input : inputs)
            if (candidates.insert(input.pack).second)
                pending.push_back(input.pack);
        // Resolve only actual encoders. An unrelated decoder's reference
        // cannot turn an otherwise playable direct pack into an encoder.
        for (auto& root : pending) {
            if (!root.starts_with("AP_0002")) continue;
            const auto it = associations.decoders.find(root);
            if (it == associations.decoders.end()) continue;
            matrix::PackLinks links;
            preflight(root, path, {}, nullptr, &links);
            if (links.input.empty() || !links.output.empty()) continue;
            if (it->second.size() != 1)
                throw BindingError(Kind::ambiguous, path + "/" + root, origin(root),
                                   "multiple decoders for Matrix input");
            candidates.erase(root);
            root = *it->second.begin();
            candidates.insert(root);
        }
        while (!pending.empty()) {
            auto id = std::move(pending.back());
            pending.pop_back();
            for (const auto& p : parents[id])
                if (candidates.insert(p).second)
                    pending.push_back(p);
        }
        return candidates;
    }

    const matrix::Pack& matrix_pack(const std::string& root, const std::string& context,
                                    bool encoding = false) {
        const auto path = context + "/" + root;
        const auto check_role = [&](bool encoder) {
            if (encoding && !encoder)
                throw BindingError(Kind::invalid, path, origin(root), "expected an encoding Matrix pack");
            if (!encoding && encoder)
                throw BindingError(Kind::unsupported, path, origin(root), "a Matrix root must define outputs");
        };
        if (const auto found = matrices.find(root); found != matrices.end()) {
            check_role(found->second.outputs.empty());
            return found->second;
        }
        matrix::PackLinks links;
        preflight(root, path, {}, nullptr, &links);
        if (links.input.empty() && links.output.empty())
            throw BindingError(Kind::invalid, path, origin(root), "Matrix pack lacks input and output links");
        check_role(links.output.empty());
        if (!edges(root, "audioPackFormatIDRef").empty())
            throw BindingError(Kind::unsupported, path, origin(root), "expected a flat Matrix pack");
        if (const auto incoming = associations.encoders.find(root); incoming != associations.encoders.end()) {
            charge(path, origin(root), incoming->second.size());
            links.encoders.insert(incoming->second.begin(), incoming->second.end());
        }
        if ((!links.input.empty() && !links.encoders.empty()) ||
            (!links.output.empty() && !links.decoders.empty()))
            throw BindingError(Kind::invalid, path, origin(root), "inconsistent Matrix pack roles");
        const matrix::Pack* encoder = nullptr;
        if (links.input.empty()) {
            if (links.encoders.empty())
                throw BindingError(Kind::invalid, path, origin(root), "decoding matrix lacks an encoder");
            if (links.encoders.size() > 1)
                throw BindingError(Kind::unsupported, path, origin(root), "multiple encoding matrices");
            encoder = &matrix_pack(*links.encoders.begin(), path, true);
        }
        const auto& matrix_channels = expand(root, context);
        const auto& inputs = expand(encoder ? encoder->id : links.input, path);
        const auto* outputs = encoding ? nullptr : &expand(links.output, path);
        auto compiled = matrix::compile(doc, properties, root, matrix_channels, inputs, outputs,
                                        result.source.sample_rate, max_time_digits, variables, matrix_fir, budget, path);
        compiled.encoder = encoder;
        for (const auto& row : compiled.rows)
            result.matrix_block_count += row.blocks.size();
        return matrices.emplace(root, std::move(compiled)).first->second;
    }

    void record_encoder(const matrix::Pack& decoder, const Selection& selected, std::size_t number,
                        const allocation::Instance& instance, const std::vector<allocation::Input>& inputs) {
        const auto& encoder = *decoder.encoder;
        const auto object = selected.objects.empty() ? std::string{} : selected.objects.back().id;
        auto [entry, fresh] = serial->rows.try_emplace(
            SerialEncoders::Instance{object, decoder.id, number, encoder.id});
        if (!fresh) return;
        const auto source = [&](std::size_t slot) {
            const auto label = instance.labels[slot];
            if (!label) return std::string{};
            const auto& uid = inputs[label - 1].uid;
            serial->tracks.emplace(uid, rows.at(uid)->track_index);
            return uid;
        };
        if (encoder.end || matrix_fir) {
            charge(selected.path, origin(encoder.id), encoder.inputs.size() + decoder.inputs.size());
            auto& channels = entry->second.emplace<SerialEncoders::TimedInputs>();
            for (std::size_t i = 0; i < encoder.inputs.size(); ++i)
                channels.raw.emplace(encoder.inputs[i].channel, source(i));
            for (const auto& bus : decoder.inputs)
                channels.buses.insert(bus.channel);
            return;
        }
        auto& buses = std::get<SerialEncoders::StaticRows>(entry->second);
        for (const auto& row : encoder.rows) {
            const auto& block = row.blocks.front();
            charge(selected.path, block.where, block.coefficients.size());
            auto& taps = buses[decoder.inputs[row.matrix_slot].channel];
            for (const auto& term : block.coefficients)
                taps.emplace_back(encoder.inputs[term.input_slot].channel, source(term.input_slot),
                                  block.gain, term.gain, term.delay_samples);
            std::ranges::sort(taps);
        }
    }

    // Each timed stage has its own ranges into its own terms. Only static
    // encoders are flattened, in which case a decode tap can expand to many terms.
    std::size_t prepare_matrix_row(const matrix::Row& row, const std::string& channel,
                                   const std::string& path, const matrix::Pack* flattened = nullptr) {
        charge(path, origin(channel), row.blocks.size() + row.term_count);
        std::vector<MatrixBlockTiming>* timing{};
        if (row.blocks.back().end) {
            auto [it, fresh] = result.matrix_timing.try_emplace(
                MatrixTimingKey{channel, flattened ? std::optional(flattened->id) : std::nullopt});
            if (fresh) {
                timing = &it->second;
                timing->reserve(row.blocks.size());
            }
        }
        std::size_t count{};
        for (const auto& block : row.blocks) {
            auto width = block.coefficients.size();
            if (flattened) {
                width = 0;
                for (const auto& coefficient : block.coefficients) {
                    const auto n = flattened->rows[coefficient.input_slot].term_count;
                    charge(path, block.where, n);
                    width += n;
                }
            }
            count += width;
            if (timing)
                timing->push_back({width, block.start_gain, block.gain, block.interpolation});
        }
        return count;
    }

    void bind_mix(BoundItem& item, const matrix::Pack& pack, const allocation::Pack& slots,
                  const allocation::Instance& instance, const std::vector<allocation::Input>& inputs,
                  const std::string& path) {
        const auto& row = pack.rows[item.slot];
        const auto* encoder = &slots == &pack.inputs ? nullptr : pack.encoder;
        // A centred filter observes each stage's own edges and clock.
        // Keep bus identities stable even when an SXML phase changes to zero.
        const auto* flattened = encoder && !encoder->end && !matrix_fir ? encoder : nullptr;
        const auto context = path + "/" + item.pack_path.front() + "/" + *item.matrix_channel_id;
        item.signal = SignalId(result.source.channels + ++mixed_signals);
        item.matrix_terms.reserve(prepare_matrix_row(row, *item.matrix_channel_id, context, flattened));
        const auto bind = [&](AdmMatrixTerm& term, std::size_t slot) {
            term.channel_id = slots[slot].channel;
            if (auto label = instance.labels[slot]) {
                term.uid = inputs[label - 1].uid;
                const auto& track = *rows.at(*term.uid);
                term.physical_track = track.track_index;
                term.chna_row = track.row;
            }
        };
        const auto check_delay = [](const matrix::Coefficient& coefficient, const matrix::Block& block,
                                    const std::string& context) {
            if (!coefficient.delay_samples)
                throw BindingError(Kind::resource_limit, context + "/delay", block.where,
                                   "Matrix delay exceeds the sample counter range");
        };
        const auto stage = [](AdmMatrixTerm& term, const matrix::Block& block,
                              const matrix::Coefficient& coefficient) {
            term.gain = block.gain * coefficient.gain;
            term.coefficient_gain = coefficient.gain;
            term.start_coefficient_gain = coefficient.start_gain;
            term.delay_samples = *coefficient.delay_samples;
            term.phase_degrees = coefficient.phase_degrees;
        };
        const auto append_bus = [&](std::size_t slot) {
            const auto& encoded = encoder->rows[slot];
            auto& bus = item.matrix_buses.emplace_back();
            bus.channel_id = pack.inputs[slot].channel;
            const auto bus_path = context + "/" + bus.channel_id;
            bus.matrix_terms.reserve(prepare_matrix_row(encoded, bus.channel_id, bus_path));
            for (const auto& part : encoded.blocks)
                for (const auto& tap : part.coefficients) {
                    check_delay(tap, part, bus_path);
                    auto& input = bus.matrix_terms.emplace_back();
                    bind(input, tap.input_slot);
                    stage(input, part, tap);
                }
        };
        std::map<std::size_t, std::size_t> buses;
        for (const auto& block : row.blocks) {
            for (std::size_t i = 0; i < block.coefficients.size(); ++i) {
                const auto& coefficient = block.coefficients[i];
                check_delay(coefficient, block, context);
                const auto slot = coefficient.input_slot;
                if (flattened) {
                    const auto& bus = flattened->rows[slot].blocks.front();
                    for (const auto& input : bus.coefficients) {
                        auto& term = item.matrix_terms.emplace_back();
                        bind(term, input.input_slot);
                        matrix::cascade(term, bus, input, pack.inputs[slot].channel, block, i, context);
                    }
                    continue;
                }
                auto& term = item.matrix_terms.emplace_back();
                stage(term, block, coefficient);
                if (!encoder) {
                    bind(term, slot);
                    continue;
                }
                // A repeated decode tap reuses the same bound encoder row,
                // but can read a different block through its own delay.
                const auto& encoded = encoder->rows[slot];
                charge(context, block.where, encoded.widest_block);
                term.channel_id = pack.inputs[slot].channel;
                if (term.delay_samples > std::numeric_limits<std::uint64_t>::max() - encoded.max_delay)
                    throw BindingError(Kind::resource_limit, context + "/" + term.channel_id + "/delay",
                                       block.where, "Matrix cascade delay exceeds the sample counter range");
                auto [it, fresh] = buses.try_emplace(slot, item.matrix_buses.size());
                term.bus_index = it->second;
                if (fresh) append_bus(slot);
            }
        }
        // A later serial frame can route a delayed bus that no current
        // decoder uses. Retain it once per instance after the first row's taps.
        if (serial && encoder && !flattened && item.slot == 0) {
            std::vector<bool> used(encoder->rows.size());
            for (const auto& output : pack.rows) {
                charge(context, output.blocks.front().where, output.blocks.size() + output.term_count);
                for (const auto& part : output.blocks)
                    for (const auto& tap : part.coefficients)
                        used[tap.input_slot] = true;
            }
            for (std::size_t slot = 0; slot < used.size(); ++slot)
                if (!used[slot]) append_bus(slot);
        }
    }

    void allocate(const Selection& selected, const std::vector<PathOccurrence>& packs,
                  const std::vector<PathOccurrence>& uids, bool fixed) {
        auto where = selected.objects.empty() ? XmlLocation{} : origin(selected.objects.back().id);
        const auto& path = selected.path;
        charge(path, where, packs.size() + uids.size());
        std::vector<allocation::Input> inputs;
        std::map<std::string, std::set<std::string>> matrix_inputs;
        std::size_t silence = 0;
        for (const auto& uid : uids) {
            if (uid.id == silence_uid) {
                ++silence;
                continue;
            }
            const auto& input = inputs.emplace_back(resolve(uid, path));
            if (input.pack.starts_with("AP_0002"))
                matrix_inputs[input.pack].insert(input.channel);
        }
        std::map<std::string, std::size_t> counts;
        for (const auto& pack : packs)
            ++counts[pack.id];
        if (!fixed)
            for (const auto& candidate : possible_roots(inputs, path))
                counts.emplace(candidate, 0);
        std::vector<allocation::Root> roots;
        for (const auto& [root, count] : counts) {
            const allocation::Pack* slots;
            if (root.starts_with("AP_0002")) {
                const auto& pack = matrix_pack(root, path);
                // BS.2127-1 §5.2.6.1.1. Encoded and pre-applied PCM both
                // identify Matrix channels. Match their actual pack membership.
                const auto carried = [&](const allocation::Pack& channels) {
                    const auto it = matrix_inputs.find(channels.front().packs.front());
                    if (it == matrix_inputs.end())
                        return false;
                    charge(path, origin(root), channels.size());
                    return std::ranges::any_of(channels, [&](const auto& channel) {
                        return it->second.contains(channel.channel);
                    });
                };
                const auto& applied = expanded.at(root);
                const bool mixed = carried(applied), operands = carried(pack.inputs);
                if (mixed && operands)
                    throw BindingError(Kind::unsupported, path + "/" + root, origin(root),
                                       "mixed input and pre-applied UIDs for one Matrix pack");
                if (mixed || operands)
                    slots = mixed ? &applied : &pack.inputs;
                else if (pack.encoder && carried(pack.encoder->inputs))
                    slots = &pack.encoder->inputs;
                else
                    throw BindingError(silence ? Kind::unsupported : Kind::contradictory, path + "/" + root,
                                       origin(root), "Matrix pack needs a UID identifying its input form");
            } else if (root.starts_with("AP_0001") || root.starts_with("AP_0003") ||
                       root.starts_with("AP_0004"))
                slots = &expand(root, path);
            else
                throw BindingError(Kind::unsupported, path + "/" + root, origin(root),
                                   "unsupported audio pack type");
            roots.push_back({root, slots, fixed ? std::optional(count) : std::nullopt});
        }
        auto assignment = allocation::solve(roots, inputs, silence, budget, path, where);
        std::map<std::string, std::size_t> instance_numbers;
        std::map<std::string, HoaPackParameters> checked_packs;
        for (const auto& instance : assignment) {
            const auto& root = roots[instance.root];
            auto instance_number = instance_numbers[root.id]++;
            const bool hoa = root.id.starts_with("AP_0004");
            const auto first = ElementId(result.items.size() + 1);
            const auto matrix = matrices.find(root.id);
            const auto* mix = matrix == matrices.end() ? nullptr : &matrix->second;
            const auto& outputs = mix ? mix->outputs : *root.slots;
            const bool needs_mix = mix && root.slots != &expanded.at(root.id);
            // A repeated root can leave one entire instance silent even when
            // the other instances have identifiable physical inputs.
            if (mix && std::ranges::all_of(instance.labels, [](auto label) { return !label; }))
                throw BindingError(Kind::unsupported, path + "/" + root.id, origin(root.id),
                                   "Matrix instance needs a UID identifying its input form");
            if (mix && mix->encoder) {
                const auto& encoder = *mix->encoder;
                charge(path, origin(encoder.id), encoder.rows.size());
                for (const auto& row : encoder.rows) {
                    const auto& id = mix->inputs[row.matrix_slot].channel;
                    const auto& last = row.blocks.back();
                    if (last.end)
                        result.matrix_encoder_clocks[id].insert(selected.origin);
                    else if (selected.duration && last.interpolation > *selected.duration)
                        throw BindingError(Kind::invalid, path + "/" + encoder.id + "/" + id, last.where,
                                           "Matrix interpolation exceeds object duration");
                }
                if (serial && root.slots == &encoder.inputs)
                    record_encoder(*mix, selected, instance_number, instance, inputs);
            }
            for (std::size_t s = 0; s < outputs.size(); ++s) {
                const auto& slot = outputs[s];
                BoundItem item;
                item.element = hoa ? first : ElementId(result.items.size() + 1);
                if (hoa)
                    item.hoa.emplace();
                auto pack_path = path;
                for (const auto& p : slot.packs) {
                    pack_path += "/" + p;
                    if (mix && p == root.id)
                        continue; // The Matrix pack and its I/O links were checked before allocation.
                    auto [pack, fresh] = checked_packs.try_emplace(p);
                    if (fresh)
                        preflight(p, pack_path, {}, hoa ? &pack->second : nullptr);
                    if (hoa)
                        inherit_hoa(*item.hoa, pack->second, pack_path, origin(p));
                }
                auto [channel, new_channel] = channels.emplace(slot.channel, result.channels.size());
                if (new_channel)
                    result.channels.push_back(
                        {slot.channel,
                         doc.definitions->lookup(adm::parseAudioChannelFormatId(slot.channel))});
                charge(path, where, selected.objects.size() + selected.ancestors.size() + slot.packs.size());
                item.content = selected.content;
                item.objects = selected.objects;
                item.ancestors = selected.ancestors;
                item.start = selected.origin;
                item.duration = selected.duration;
                item.gain = selected.gain;
                item.offset = selected.offset;
                item.pack_path = slot.packs;
                item.channel_index = channel->second;
                item.pack_instance = instance_number;
                item.slot = s;
                if (slot.channel.starts_with("AC_0001") && !doc.elements.contains(slot.packs.back()))
                    item.common_pack_id = slot.packs.back();
                const auto source_slot = mix ? mix->rows[s].matrix_slot : s;
                if (mix) {
                    if (mix->encoder)
                        item.matrix_encode_pack_id = mix->encoder->id;
                    item.matrix_channel_id = expanded.at(root.id)[source_slot].channel;
                    const auto& last = mix->rows[s].blocks.back();
                    item.matrix_end = mix->encoder ? std::max(last.end, mix->encoder->end) : last.end;
                    if (!last.end && item.duration && last.interpolation > *item.duration)
                        throw BindingError(Kind::invalid, path + "/" + root.id + "/" + *item.matrix_channel_id,
                                           last.where, "Matrix interpolation exceeds object duration");
                }
                if (needs_mix)
                    bind_mix(item, *mix, *root.slots, instance, inputs, path);
                else if (auto label = instance.labels[source_slot]) {
                    item.uid = inputs[label - 1].uid;
                    item.track = *rows.at(*item.uid);
                    item.signal = SignalId(item.track->track_index);
                } else
                    item.signal = SignalId(std::numeric_limits<std::uint64_t>::max());
                result.items.push_back(std::move(item));
            }
        }
    }

    // Each object listing audioComplementaryObjectIDRefs is the default of a
    // group of mutually exclusive objects. A request chooses another member;
    // every member but the chosen one is pruned.
    void complementary() {
        for (const auto& [id, element] : doc.elements) {
            Group group{{id}, id};
            for (const auto& ref : element.references)
                if (ref.field == "audioComplementaryObjectIDRef" &&
                    std::find(group.members.begin(), group.members.end(), ref.id) == group.members.end())
                    group.members.push_back(ref.id);
            if (group.members.size() > 1)
                groups.push_back(std::move(group));
        }
        for (std::size_t g = 0; g < groups.size(); ++g)
            for (const auto& member : groups[g].members)
                if (!group_of.emplace(member, g).second)
                    throw BindingError(Kind::invalid, member, origin(member),
                                       "object in more than one complementary group");
        for (const auto& requested : requested_objects) {
            std::string id;
            try {
                id = adm::formatId(adm::parseAudioObjectId(requested));
            } catch (const std::bad_alloc&) {
                throw;
            } catch (const std::exception&) {
                throw BindingError(Kind::invalid_request, requested, {}, "not an audioObject ID");
            }
            const auto found = group_of.find(id);
            if (found == group_of.end())
                throw BindingError(Kind::invalid_request, id, origin(id), "not in a complementary group");
            auto& group = groups[found->second];
            if (group.requested)
                throw BindingError(Kind::invalid_request, id, origin(id),
                                   "second choice in the complementary group of " + group.members.front() +
                                       " besides " + group.chosen);
            group.chosen = id;
            group.requested = true;
        }
        for (const auto& group : groups)
            for (const auto& member : group.members)
                if (member != group.chosen)
                    ignored.insert(member);
    }

    // Constituent membership includes ordinary descendants behind a pruned
    // complementary branch. Such a member is a valid but inactive AVS target.
    std::set<std::string> constituents(const std::string& content, bool prune) {
        std::set<std::string> seen;
        std::vector<std::string> pending;
        const auto enqueue = [&](const std::string& id) {
            const auto& refs = edges(id, "audioObjectIDRef");
            charge(id, origin(id), refs.size());
            for (const auto& r : refs)
                if ((!prune || !ignored.contains(r.id)) && seen.insert(r.id).second)
                    pending.push_back(r.id);
        };
        enqueue(content);
        while (!pending.empty()) {
            auto id = std::move(pending.back());
            pending.pop_back();
            charge(id, origin(id));
            enqueue(id);
        }
        return seen;
    }

    void select_alternatives(const std::string& programme, const std::vector<PathOccurrence>& contents) {
        std::set<std::string> owners{programme};
        for (const auto& c : contents)
            owners.insert(c.id);
        std::map<std::string, std::vector<SourceRef>> refs;
        for (const auto& id : owners)
            for (const auto& r : doc.elements.at(id).references)
                if (r.field == "alternativeValueSetIDRef")
                    refs[id].push_back(r);
        if (refs.empty())
            return;

        std::set<std::string> programme_all, programme_selected;
        auto collect = [&](const std::string& id, const auto& all, const auto& selected) {
            for (const auto& ref : refs[id]) {
                // Source projection has checked definition ownership and resolution.
                const auto target = "AO_" + ref.id.substr(4, 4);
                if (!all.contains(target))
                    throw BindingError(Kind::invalid, id + "/" + ref.id, ref.where,
                                       "AVS outside constituent objects");
                if (selected.contains(target))
                    alternatives[target].push_back({id, ref});
            }
        };
        for (const auto& id : owners) {
            if (id == programme || (!refs.contains(id) && !refs.contains(programme)))
                continue;
            auto all = constituents(id, false);
            auto selected = constituents(id, true);
            if (refs.contains(id))
                collect(id, all, selected);
            programme_all.insert(all.begin(), all.end());
            programme_selected.insert(selected.begin(), selected.end());
        }
        collect(programme, programme_all, programme_selected);
        for (const auto& [target, active] : alternatives)
            if (active.size() > 1)
                throw BindingError(Kind::invalid, active.back().referrer + "/" + target,
                                   active.back().reference.where,
                                   "multiple active AVS references including " + active.front().reference.id +
                                       " and " + active.back().reference.id);
    }

    void visit(const Selection& parent, const PathOccurrence& edge) {
        charge(edge.id, edge.where);
        if (const auto group = group_of.find(edge.id); group != group_of.end())
            reached_groups.insert(group->second);
        if (ignored.contains(edge.id))
            return;
        visited_objects.insert(edge.id);
        Selection selected = parent;
        selected.objects.push_back(edge);
        selected.path = parent.path.empty() ? edge.id : parent.path + "/" + edge.id;
        const auto& path = selected.path;
        charge(path, edge.where, selected.objects.size());
        const auto& e = doc.elements.at(edge.id);
        if (const auto active = alternatives.find(edge.id); active != alternatives.end()) {
            const auto& a = active->second.front();
            if (a.referrer == result.programme || (selected.content && a.referrer == selected.content->id))
                selected.objects.back().alternative = a.reference.id;
        }
        const auto& object = selected.objects.back();
        const auto alternative = object.alternative.empty()
                                     ? Alternative{}
                                     : alternative_values(object.id, object.alternative, path);
        const auto position = preflight(edge.id, path, alternative.head_locked_replaced);
        selected.origin = e.start ? e.start->seconds : ExactSeconds{};
        selected.duration = e.duration ? std::optional(e.duration->seconds) : std::nullopt;
        frames_ceil(selected.origin, result.source.sample_rate, path, e.where);
        if (selected.duration)
            frames_ceil(selected.origin + *selected.duration, result.source.sample_rate, path,
                        e.duration->where);
        if (!parent.objects.empty() && selected.origin < parent.origin)
            throw BindingError(Kind::invalid, path, e.where, "object starts before its parent");
        if (parent.duration)
            selected.ancestors.push_back(
                {parent.objects.back().id, parent.origin, parent.origin + *parent.duration});
        if (!selected.ancestors.empty()) {
            const auto& bound = selected.ancestors.back();
            if (selected.origin > bound.end ||
                (selected.duration && selected.origin + *selected.duration > bound.end))
                throw BindingError(Kind::invalid, path, e.where,
                                   "object exceeds explicit ancestor " + bound.id);
            if (!selected.duration && !result.implicit_containment) {
                const auto programme_length = result.declared_duration.value_or(
                    ExactSeconds(result.source.frame_count, result.source.sample_rate));
                if (selected.origin + programme_length > bound.end)
                    result.implicit_containment.emplace(
                        Kind::unsupported, path, e.where,
                        "unspecified object duration exceeds explicit ancestor " + bound.id +
                            " under programme-duration default");
            }
        }
        const auto& children = edges(edge.id, "audioObjectIDRef");
        apply_object_controls(selected, alternative, position);
        const auto& packs = edges(edge.id, "audioPackFormatIDRef");
        const auto& uids = edges(edge.id, "audioTrackUIDRef");
        if (!packs.empty() || !uids.empty())
            allocate(selected, packs, uids, true);
        for (const auto& child : children)
            visit(selected, child);
    }

  public:
    Compiler(std::shared_ptr<const ParsedDocument> source, PcmFormat pcm, BindingLimits limits,
             std::vector<std::string> complementary_objects, SerialEncoders* encoders_out,
             const std::optional<AdmMatrixVariables>& matrix_variables, bool fir,
             const AdmObjectControls& object_controls)
        : result{std::move(source), pcm}, doc(*result.document), budget{limits.max_work}, serial(encoders_out),
          variables(matrix_variables), controls(object_controls), matrix_fir(fir), max_time_digits(limits.max_time_digits),
          requested_objects(std::move(complementary_objects)) {
        for (const auto& [id, e] : doc.elements) {
            if (!id.starts_with("AT_") && !id.starts_with("AS_"))
                continue;
            for (const auto& r : e.references) {
                if (r.field == "audioStreamFormatIDRef")
                    stream_claims[id].emplace_back(r.id, r.where);
                else if (r.field == "audioTrackFormatIDRef")
                    stream_claims[r.id].emplace_back(id, r.where);
            }
        }
        for (const auto& row : doc.chna)
            rows.emplace(adm::formatId(adm::parseAudioTrackUidId(row.uid)), &row);
        for (const auto& p : doc.properties) {
            if (p.kind != PropertyKind::processing)
                continue;
            if (!p.alternative_id.empty()) {
                // AVS IDs are unique and include the owning object's ID.
                properties[p.alternative_id].push_back(&p);
            } else if (p.owner_id.starts_with("AC_0002") || !p.owner_id.starts_with("AC_")) {
                properties[p.owner_id].push_back(&p);
                associations.index(p);
            }
        }
    }

    BoundPresentation run(std::optional<std::string> requested) {
        preflight({}, "audioFormatExtended");
        if (!result.source.sample_rate)
            throw BindingError(Kind::invalid, "PCM", {}, "zero sample rate");
        result.readable_frames = result.source.frame_count;
        if (requested) {
            try {
                result.programme = adm::formatId(adm::parseAudioProgrammeId(*requested));
            } catch (const std::bad_alloc&) {
                throw;
            } catch (const std::exception&) {
                throw BindingError(Kind::missing_programme, *requested, {}, "unknown requested programme");
            }
            if (!doc.elements.contains(*result.programme))
                throw BindingError(Kind::missing_programme, *requested, {}, "unknown requested programme");
        } else {
            result.programme = default_programme_id(doc);
        }
        complementary();
        if (result.programme) {
            const auto& id = *result.programme;
            const auto& p = doc.elements.at(id);
            preflight(id, id);
            if (p.end) {
                result.declared_duration = p.end->seconds - (p.start ? p.start->seconds : ExactSeconds{});
                result.declared_frames =
                    frames_ceil(*result.declared_duration, result.source.sample_rate, id, p.end->where);
                result.readable_frames = std::min(*result.declared_frames, result.source.frame_count);
            }
            result.reference_screen = reference_screen(id);
            const auto& contents = edges(id, "audioContentIDRef");
            select_alternatives(id, contents);
            for (const auto& content : contents) {
                charge(content.id, content.where);
                Selection s;
                s.content = content;
                s.path = id + "/" + content.id;
                preflight(content.id, s.path);
                for (const auto& root : edges(content.id, "audioObjectIDRef"))
                    visit(s, root);
            }
        } else {
            std::set<std::string> children;
            std::vector<PathOccurrence> objects;
            for (const auto& [id, e] : doc.elements) {
                if (!id.starts_with("AO_"))
                    continue;
                objects.push_back({id, 0, e.where});
                for (const auto& r : e.references)
                    if (r.field == "audioObjectIDRef")
                        children.insert(r.id);
            }
            if (objects.empty()) {
                Selection s;
                s.path = "CHNA";
                std::vector<PathOccurrence> tracks;
                for (const auto& [id, row] : rows)
                    if (row->track_ref != unassigned_track_format)
                        tracks.push_back({id, 0, {0, 0, 0, row->row}});
                if (!tracks.empty())
                    allocate(s, {}, tracks, false);
            } else
                for (const auto& object : objects)
                    if (!children.contains(object.id))
                        visit({}, object);
        }
        if (result.readable_frames > std::numeric_limits<std::int64_t>::max())
            throw BindingError(Kind::invalid, "PCM", {}, "readable frames outside the scene timeline");
        for (const auto& group : groups)
            if (group.requested && !visited_objects.contains(group.chosen))
                throw BindingError(Kind::invalid_request, group.chosen, origin(group.chosen),
                                   "chosen complementary object outside the presentation");
        for (const auto g : reached_groups)
            result.complementary_groups.push_back({groups[g].members, groups[g].chosen});
        result.work = budget.used;
        return std::move(result);
    }
};
} // namespace

BoundPresentation compile_presentation(std::shared_ptr<const ParsedDocument> document, const PcmFormat& pcm,
                                       std::optional<std::string> programme, const BindingLimits& limits,
                                       const std::vector<std::string>& complementary_objects, SerialEncoders* serial,
                                       const std::optional<AdmMatrixVariables>& variables, bool matrix_fir,
                                       const AdmObjectControls& controls) {
    return Compiler(std::move(document), pcm, limits, complementary_objects, serial, variables, matrix_fir, controls)
        .run(std::move(programme));
}
} // namespace ooa::adm_detail
