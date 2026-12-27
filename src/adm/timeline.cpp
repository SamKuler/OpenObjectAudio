// SPDX-License-Identifier: Apache-2.0
#include "timeline.hpp"

#include <adm/elements.hpp>
#include <adm/utilities/id_assignment.hpp>

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <limits>
#include <map>
#include <span>

namespace ooa::adm_detail {
namespace {
using Kind = BindingErrorKind;
using Integer = boost::multiprecision::cpp_int;
// Times below are exact samples relative to the owning channel's object origin.
using Samples = ExactSeconds;
struct HoaTarget {
    std::uint32_t order;
    std::int32_t degree;
    std::optional<std::string> normalization; // A shared channel may inherit different pack defaults.
    std::optional<double> nfc_ref_dist;
    bool screen_ref;
    double gain;
};
using Target = std::variant<AdmPolarState, AdmCartesianState, AdmDirectSpeaker, HoaTarget>;

template <class T>
constexpr bool object_state = std::is_same_v<T, AdmPolarState> || std::is_same_v<T, AdmCartesianState>;

struct Block {
    Samples begin, ramp_end;
    std::optional<Samples> end; // One untimed block has an open end.
    Target target;
    // Empty optional means these labels alone exceed the frame budget.
    std::optional<std::size_t> label_bytes;
    bool from_previous{};
};

struct Channel {
    std::vector<Block> blocks;
    std::size_t loudest{};
    bool ramps{}; // A DirectSpeakers block automates its gain from its predecessor.
    bool all_polar{true}, all_cartesian{true};
    double min_elevation{90}, max_elevation{-90};
    Samples untimed_jump_length; // Compared with each owning object's explicit duration.
};

struct ElementTime {
    std::size_t item; // First slot of the element.
    Samples origin;
    std::int64_t end; // Readable exclusive end of the object, clipped to PCM.
    std::optional<HoaScene> hoa;
};

struct Context {
    std::string path;
    XmlLocation where;
    [[noreturn]] void fail(Kind kind, std::string field, std::string detail) const {
        throw BindingError(kind, field.empty() ? path : path + "/" + field, where, std::move(detail));
    }
};

std::string item_path(const BoundPresentation& bound, const BoundItem& item) {
    auto path = bound.programme.value_or("");
    auto append = [&](const std::string& id) {
        if (!path.empty())
            path += '/';
        path += id;
    };
    if (item.content)
        append(item.content->id);
    for (const auto& object : item.objects)
        append(object.id);
    for (const auto& pack : item.pack_path)
        append(pack);
    append(bound.channels.at(item.channel_index).id);
    return path;
}

const SourceElement* authored(const ParsedDocument& doc, const std::string& channel) {
    const auto iter = doc.elements.find(channel);
    return iter == doc.elements.end() ? nullptr : &iter->second;
}

Context block_context(const Context& channel, const SourceElement* source, std::size_t index) {
    const auto* block = source ? &source->blocks.at(index) : nullptr;
    auto name = block && !block->id.empty() ? block->id : std::string("audioBlockFormat");
    return {channel.path + "/" + name + "[" + std::to_string(index) + "]",
            block ? block->where : channel.where};
}

template <class Parameter, class Container> std::optional<double> parameter(const Container& source) {
    if (source.template has<Parameter>())
        return source.template get<Parameter>().get();
    return {};
}

double block_gain(const Target& target) {
    return std::visit([](const auto& state) { return state.gain; }, target);
}

// Project each endpoint onto its own object path. The channel (including
// any inherited S-ADM predecessor) remains in the authored coordinates.
template <class State> State object_target(const Target& target, const BoundItem& item) {
    auto state = std::get<State>(target);
    state.gain *= item.gain;
    const auto& offset = item.offset;
    if constexpr (std::is_same_v<State, AdmPolarState>) {
        state.azimuth += offset.azimuth;
        if (state.azimuth < -180 || state.azimuth > 180)
            state.azimuth = std::remainder(state.azimuth, 360.);
        state.elevation += offset.elevation;
        state.distance = std::max(0., state.distance + offset.distance);
    } else {
        state.x += offset.x;
        state.y += offset.y;
        state.z += offset.z;
    }
    return state;
}

template <class Position> PolarPosition polar(const Position& pos) {
    return {pos.template get<adm::Azimuth>().get(), pos.template get<adm::Elevation>().get(),
            pos.template get<adm::Distance>().get()};
}

template <class Position> CartesianPosition cartesian(const Position& pos) {
    return {pos.template get<adm::X>().get(), pos.template get<adm::Y>().get(),
            pos.template has<adm::Z>() ? pos.template get<adm::Z>().get() : 0.0};
}

// BS.2076 bounds polar width and height to 360 degrees; sizes are nonnegative.
// The BS.2127 section 10 conversion of a Cartesian size is defined up to 1,
// which already spans every direction.
AdmExtent read_extent(const adm::AudioBlockFormatObjects& block, bool polar, const Context& ctx) {
    const AdmExtent extent{block.get<adm::Width>().get(), block.get<adm::Height>().get(),
                           block.get<adm::Depth>().get()};
    const auto check = [&](double value, const char* field, bool angle) {
        if (!std::isfinite(value) || value < 0 || (angle && value > 360.0))
            ctx.fail(Kind::invalid, field, angle ? "size outside 0 to 360 degrees" : "negative or non-finite size");
        if (!polar && value > 1.0)
            ctx.fail(Kind::unsupported, field, "Cartesian size above 1 has no BS.2127 conversion");
    };
    check(extent.width, "width", polar);
    check(extent.height, "height", polar);
    check(extent.depth, "depth", false);
    return extent;
}

// The coordinates decide the system; document parsing rejects a contrary flag.
Target read_target(const adm::AudioBlockFormatObjects& block, const adm::AudioChannelFormat&,
                   const SourceBlock*, const Context& ctx, unsigned version) {
    const double gain = block.get<adm::Gain>().asLinear();
    if (block.has<adm::CartesianPosition>()) {
        const auto p = cartesian(block.get<adm::CartesianPosition>());
        if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
            ctx.fail(Kind::invalid, "position", "non-finite Cartesian position");
        return AdmCartesianState{p.x, p.y, p.z, gain, read_extent(block, false, ctx),
                                 double(block.get<adm::Diffuse>().get())};
    }
    const auto p = polar(block.get<adm::SphericalPosition>());
    if (!std::isfinite(p.distance) || p.distance < 0)
        ctx.fail(Kind::invalid, "position/distance", "negative or non-finite distance");
    AdmPolarState state{p.azimuth, p.elevation, p.distance, gain, read_extent(block, true, ctx)};
    state.diffuse = block.get<adm::Diffuse>().get();
    const auto lock = block.get<adm::ChannelLock>();
    if (lock.get<adm::ChannelLockFlag>().get())
        state.channel_lock = AdmChannelLock{parameter<adm::MaxDistance>(lock)};
    const auto divergence = block.get<adm::ObjectDivergence>();
    state.divergence.value = divergence.get<adm::Divergence>().get();
    // BS.2076-2 changed the default azimuthRange from 45 to 0 degrees.
    state.divergence.azimuth_range = divergence.isDefault<adm::AzimuthRange>()
                                         ? (version >= 2 ? 0.0 : 45.0)
                                         : double(divergence.get<adm::AzimuthRange>().get());
    return state;
}

AdmDirectSpeaker read_target(const adm::AudioBlockFormatDirectSpeakers& block,
                             const adm::AudioChannelFormat& channel, const SourceBlock* source,
                             const Context& ctx, unsigned) {
    AdmDirectSpeaker result;
    if (block.has<adm::CartesianSpeakerPosition>()) {
        const auto p = block.get<adm::CartesianSpeakerPosition>();
        result.cartesian = cartesian(p);
        result.x_min = parameter<adm::XMin>(p);
        result.x_max = parameter<adm::XMax>(p);
        result.y_min = parameter<adm::YMin>(p);
        result.y_max = parameter<adm::YMax>(p);
        result.z_min = parameter<adm::ZMin>(p);
        result.z_max = parameter<adm::ZMax>(p);
        const auto& pos = *result.cartesian;
        if (result.x_min.value_or(pos.x) > result.x_max.value_or(pos.x) ||
            result.y_min.value_or(pos.y) > result.y_max.value_or(pos.y) ||
            result.z_min.value_or(pos.z) > result.z_max.value_or(pos.z))
            ctx.fail(Kind::invalid, "position/bound", "reversed speaker bounds");
    } else {
        const auto p = block.get<adm::SphericalSpeakerPosition>();
        result.position = polar(p);
        result.azimuth_min = parameter<adm::AzimuthMin>(p);
        result.azimuth_max = parameter<adm::AzimuthMax>(p);
        result.elevation_min = parameter<adm::ElevationMin>(p);
        result.elevation_max = parameter<adm::ElevationMax>(p);
        result.distance_min = parameter<adm::DistanceMin>(p);
        result.distance_max = parameter<adm::DistanceMax>(p);
        if (result.elevation_min.value_or(result.position.elevation) >
                result.elevation_max.value_or(result.position.elevation) ||
            result.distance_min.value_or(result.position.distance) >
                result.distance_max.value_or(result.position.distance))
            ctx.fail(Kind::invalid, "position/bound", "reversed speaker bounds");
    }
    if (source) {
        result.speaker_labels = source->speaker_labels;
    } else {
        for (const auto& label : block.get<adm::SpeakerLabels>())
            result.speaker_labels.push_back(label.get());
    }
    if (channel.has<adm::Frequency>()) {
        const auto frequency = channel.get<adm::Frequency>();
        result.low_pass = parameter<adm::LowPass>(frequency);
        result.high_pass = parameter<adm::HighPass>(frequency);
    }
    result.gain = block.get<adm::Gain>().asLinear();
    return result;
}

HoaTarget read_target(const adm::AudioBlockFormatHoa& block, const adm::AudioChannelFormat&,
                      const SourceBlock*, const Context& ctx, unsigned) {
    const auto order = block.get<adm::Order>().get();
    const auto degree = block.get<adm::Degree>().get();
    if (order < 0 || degree < -order || degree > order)
        ctx.fail(Kind::invalid, "order/degree", "HOA requires nonnegative order and |degree| <= order");
    if (order > 31)
        ctx.fail(Kind::unsupported, "order", "HOA order exceeds 31");
    HoaTarget target{static_cast<std::uint32_t>(order), degree, {}, {},
                     block.get<adm::ScreenRef>().get(), block.get<adm::Gain>().asLinear()};
    if (!block.isDefault<adm::NfcRefDist>())
        target.nfc_ref_dist = block.get<adm::NfcRefDist>().get();
    if (!block.isDefault<adm::Normalization>())
        target.normalization = block.get<adm::Normalization>().get();
    return target;
}

bool polar_block(const adm::AudioBlockFormatObjects& b) { return !b.has<adm::CartesianPosition>(); }

bool edge_lock_attribute(const SourceProperty& p) {
    return p.attribute && !p.parent_property && p.path == "audioBlockFormat/position" &&
           p.local_name == "screenEdgeLock";
}

template <class Position> AdmScreenEdgeLock edge_lock(const Position& position) {
    AdmScreenEdgeLock lock;
    if (!position.template has<adm::ScreenEdgeLock>())
        return lock;
    const auto edges = position.template get<adm::ScreenEdgeLock>();
    if (edges.template has<adm::HorizontalEdge>())
        lock.horizontal = edges.template get<adm::HorizontalEdge>().get() == "left" ? AdmScreenEdge::left
                                                                                 : AdmScreenEdge::right;
    if (edges.template has<adm::VerticalEdge>())
        lock.vertical = edges.template get<adm::VerticalEdge>().get() == "top" ? AdmScreenEdge::top
                                                                             : AdmScreenEdge::bottom;
    return lock;
}

// libadm reads screenEdgeLock only from the unbounded azimuth and elevation
// positions and drops it elsewhere, so each authored attribute must appear.
void check_edge_locks(const std::vector<const SourceProperty*>& properties, std::size_t block,
                      const AdmScreenEdgeLock& lock, const Context& ctx) {
    const auto authored = std::count_if(properties.begin(), properties.end(), [&](const SourceProperty* p) {
        return p->block_index == block && edge_lock_attribute(*p);
    });
    const auto read = int(lock.horizontal != AdmScreenEdge::none) + int(lock.vertical != AdmScreenEdge::none);
    if (authored != read)
        ctx.fail(Kind::invalid, "position/screenEdgeLock",
                 "screenEdgeLock belongs on the azimuth or elevation position itself");
}

bool consumed(const SourceProperty& p, const adm::AudioBlockFormatObjects& b, const SourceBlock&) {
    // BS.2127 handles screens for Cartesian blocks with allocentric compensation.
    if (edge_lock_attribute(p))
        return polar_block(b);
    if (p.attribute && !p.parent_property) {
        // BS.2127 locks polar blocks to the real loudspeakers; Cartesian blocks
        // lock in the allocentric panner, which this renderer does not have.
        if (p.path == "audioBlockFormat/channelLock" && p.local_name == "maxDistance")
            return polar_block(b) || !b.get<adm::ChannelLock>().get<adm::ChannelLockFlag>().get();
        if (p.path == "audioBlockFormat/objectDivergence" && p.local_name == "azimuthRange")
            return polar_block(b) || b.get<adm::ObjectDivergence>().get<adm::Divergence>().get() == 0;
    }
    if (p.attribute || p.parent_property || p.path != "audioBlockFormat")
        return false;
    if (p.local_name == "cartesian")
        return true; // read_target follows the coordinates the flag agrees with.
    if (p.local_name == "width" || p.local_name == "height" || p.local_name == "depth")
        return true; // read_extent
    if (p.local_name == "diffuse")
        return true; // read_target
    if (p.local_name == "screenRef")
        return polar_block(b) || !b.get<adm::ScreenRef>().get();
    if (p.local_name == "channelLock")
        return polar_block(b) || !b.get<adm::ChannelLock>().get<adm::ChannelLockFlag>().get();
    if (p.local_name == "objectDivergence")
        return polar_block(b) || b.get<adm::ObjectDivergence>().get<adm::Divergence>().get() == 0;
    return false;
}

bool consumed(const SourceProperty& p, const adm::AudioBlockFormatDirectSpeakers&, const SourceBlock&) {
    if (edge_lock_attribute(p))
        return true;
    if (p.attribute || p.parent_property || p.path != "audioBlockFormat")
        return false;
    if (p.local_name == "cartesian")
        return true;
    if (p.local_name == "jumpPosition")
        return true; // read_channel follows BS.2076-3 for a stated jumpPosition.
    return false;
}

bool consumed(const SourceProperty& p, const adm::AudioBlockFormatHoa&, const SourceBlock& source) {
    if (p.attribute || p.parent_property || p.path != "audioBlockFormat") return false;
    if (p.local_name == "jumpPosition")
        return p.value == "1" && (!source.interpolation_length || source.interpolation_length->seconds == Samples{});
    return p.local_name == "order" || p.local_name == "degree" || p.local_name == "normalization" ||
           p.local_name == "nfcRefDist" || p.local_name == "screenRef";
}

// The zoneExclusion element of a block that p is, or lies within.
const SourceProperty* zone_root(const ParsedDocument& doc, const SourceProperty& p) {
    const auto* root = &p;
    while (root->parent_property)
        root = &doc.properties[*root->parent_property];
    return !root->attribute && root->path == "audioBlockFormat" && root->local_name == "zoneExclusion" ? root
                                                                                                         : nullptr;
}

// libadm keeps no zones, so they come from the recorded source properties:
// each zone element directly inside zoneExclusion, with either the four polar
// or the six Cartesian bounds as attributes.
std::vector<AdmZone> read_zones(const ParsedDocument& doc, const std::vector<const SourceProperty*>& properties,
                                std::size_t block, const Context& ctx) {
    std::vector<AdmZone> zones;
    for (const auto* zone : properties) {
        if (zone->block_index != block || zone->attribute || !zone->parent_property ||
            zone->local_name != "zone" || doc.properties[*zone->parent_property].parent_property ||
            !zone_root(doc, *zone))
            continue;
        const auto index = static_cast<std::size_t>(zone - doc.properties.data());
        std::map<std::string, double> bounds;
        for (const auto* a : properties) {
            if (!a->attribute || a->parent_property != index)
                continue;
            const auto value = xml_number(a->value);
            if (!value)
                Context{ctx.path, a->where}.fail(Kind::invalid, "zoneExclusion/zone/" + a->local_name,
                                                 "zone bound is not a finite number");
            bounds[a->local_name] = *value;
        }
        const auto has = [&](std::initializer_list<const char*> keys) {
            return bounds.size() == keys.size() &&
                   std::all_of(keys.begin(), keys.end(), [&](const char* k) { return bounds.contains(k); });
        };
        if (has({"minElevation", "maxElevation", "minAzimuth", "maxAzimuth"}))
            zones.push_back(AdmPolarZone{bounds["minElevation"], bounds["maxElevation"], bounds["minAzimuth"],
                                         bounds["maxAzimuth"]});
        else if (has({"minX", "maxX", "minY", "maxY", "minZ", "maxZ"}))
            zones.push_back(AdmCartesianZone{bounds["minX"], bounds["maxX"], bounds["minY"], bounds["maxY"],
                                             bounds["minZ"], bounds["maxZ"]});
        else
            Context{ctx.path, zone->where}.fail(Kind::invalid, "zoneExclusion/zone",
                                                "a zone needs the four polar or the six Cartesian bounds");
    }
    return zones;
}

template <class B>
bool supported_property(const ParsedDocument& doc, const SourceProperty& p, const B& b,
                        const SourceBlock& source) {
    // Zones of polar Objects blocks: zone elements directly inside
    // zoneExclusion and their attributes, which read_zones checks.
    if constexpr (std::is_same_v<B, adm::AudioBlockFormatObjects>) {
        if (zone_root(doc, p)) {
            if (!polar_block(b))
                return false;
            if (!p.parent_property)
                return !p.attribute;
            const auto& parent = doc.properties[*p.parent_property];
            if (!p.attribute)
                return p.local_name == "zone" && !parent.parent_property;
            return !parent.attribute && parent.local_name == "zone" && parent.parent_property &&
                   !doc.properties[*parent.parent_property].parent_property;
        }
    }
    if (!p.parent_property && p.path == "audioBlockFormat" && !p.attribute) {
        if (p.local_name == "headLocked")
            return !b.template get<adm::HeadLocked>().get();
        if (p.local_name == "importance")
            return b.template get<adm::Importance>().get() == 10;
        if (p.local_name == "headphoneVirtualise")
            return p.value.find_first_not_of(" \r\n\t") == std::string::npos;
    }
    if (p.parent_property && p.attribute) {
        const auto& parent = doc.properties[*p.parent_property];
        if (!parent.parent_property && parent.path == "audioBlockFormat" &&
            parent.local_name == "headphoneVirtualise") {
            auto headphone = b.template get<adm::HeadphoneVirtualise>();
            if (p.local_name == "bypass")
                return !headphone.template get<adm::Bypass>().get();
            if (p.local_name == "DRR")
                return headphone.template get<adm::DirectToReverberantRatio>().get() == 130;
        }
    }
    return consumed(p, b, source);
}

// Everything but the gain, which a DirectSpeakers ramp may change.
bool same_routing(const AdmDirectSpeaker& a, const AdmDirectSpeaker& b) {
    const auto& p = a.position;
    const auto& q = b.position;
    const auto xyz = [](const std::optional<CartesianPosition>& c) {
        return c ? std::optional(std::array{c->x, c->y, c->z}) : std::nullopt;
    };
    return p.azimuth == q.azimuth && p.elevation == q.elevation && p.distance == q.distance &&
           xyz(a.cartesian) == xyz(b.cartesian) && a.speaker_labels == b.speaker_labels &&
           a.x_min == b.x_min && a.x_max == b.x_max && a.y_min == b.y_min &&
           a.y_max == b.y_max && a.z_min == b.z_min && a.z_max == b.z_max &&
           a.azimuth_min == b.azimuth_min && a.azimuth_max == b.azimuth_max && a.elevation_min == b.elevation_min &&
           a.elevation_max == b.elevation_max && a.distance_min == b.distance_min &&
           a.distance_max == b.distance_max && a.low_pass == b.low_pass && a.high_pass == b.high_pass &&
           a.screen_edge_lock.horizontal == b.screen_edge_lock.horizontal &&
           a.screen_edge_lock.vertical == b.screen_edge_lock.vertical;
}

bool charge(std::size_t& remaining, std::size_t bytes) {
    if (bytes > remaining)
        return false;
    remaining -= bytes;
    return true;
}

std::optional<std::size_t> label_bytes(const std::vector<std::string>& labels, std::size_t limit) {
    if (labels.empty())
        return 0;
    auto remaining = limit;
    if (!charge(remaining, sizeof(labels)) || !charge(remaining, labels.size() * sizeof(std::string)))
        return {};
    for (const auto& label : labels)
        if (!charge(remaining, label.size() + 1))
            return {};
    return limit - remaining;
}

template <class B>
Channel read_channel(const BoundPresentation& bound, const BoundChannel& channel, const Context& ctx,
                     const std::vector<const SourceProperty*>& properties, std::size_t& remaining,
                     std::size_t frame_metadata_limit) {
    const auto* source = authored(*bound.document, channel.id);
    auto typed = channel.definition->getElements<B>();
    if (typed.empty() || (source && typed.size() != source->blocks.size()))
        ctx.fail(Kind::invalid, "audioBlockFormat", "source and typed block counts disagree or are empty");
    if (!source && (!adm::isCommonDefinitionsId(channel.definition->get<adm::AudioChannelFormatId>()) ||
                    typed.size() != 1 || typed.front().template has<adm::Duration>() ||
                    !typed.front().template isDefault<adm::Rtime>()))
        ctx.fail(Kind::invalid, "audioBlockFormat", "expected an untimed common definition");
    if (typed.size() > remaining)
        ctx.fail(Kind::resource_limit, {}, "shared block limit");
    remaining -= typed.size();
    for (auto* p : properties) {
        if (p->block_index && *p->block_index >= typed.size())
            ctx.fail(Kind::invalid, p->path, "property has no corresponding block");
        const auto scope = p->block_index ? block_context(ctx, source, *p->block_index) : ctx;
        if (!p->block_index || !supported_property(*bound.document, *p, typed[*p->block_index],
                                                   source->blocks.at(*p->block_index)))
            Context{scope.path, p->where}.fail(Kind::unsupported, p->path + "/" + p->local_name,
                                               "unsupported selected ADM property");
    }
    // The source projection appends each channel's properties in block order.
    std::span<const SourceProperty* const> hoa_properties(properties);
    Channel result;
    result.blocks.reserve(typed.size());
    const Samples rate(bound.source.sample_rate);
    for (const auto& value : typed) {
        const auto index = result.blocks.size();
        const auto block_ctx = block_context(ctx, source, index);
        const SourceBlock* raw = source ? &source->blocks[index] : nullptr;
        if (raw && !raw->id.empty() &&
            raw->id != adm::formatId(value.template get<adm::AudioBlockFormatId>()))
            block_ctx.fail(Kind::invalid, "audioBlockFormatID", "source and typed block IDs disagree");
        Block block;
        block.target = read_target(value, *channel.definition, raw, block_ctx,
                                   bound.document->explicit_version.value_or(0));
        if constexpr (std::is_same_v<B, adm::AudioBlockFormatHoa>) {
            auto& part = std::get<HoaTarget>(block.target);
            // libadm supplies zero for missing indices and rounds radii to float.
            // Read the original fields once per authored block.
            bool order{}, degree{};
            while (!hoa_properties.empty() && hoa_properties.front()->block_index == index) {
                const auto& p = *hoa_properties.front();
                hoa_properties = hoa_properties.subspan(1);
                if (p.local_name == "order") order = true;
                if (p.local_name == "degree") degree = true;
                if (p.local_name == "nfcRefDist") {
                    const auto radius = xml_number(p.value);
                    if (!radius || *radius < 0)
                        block_ctx.fail(Kind::invalid, "nfcRefDist", "invalid HOA reference distance");
                    part.nfc_ref_dist = radius;
                }
            }
            if (raw && (!order || !degree))
                block_ctx.fail(Kind::invalid, order ? "degree" : "order", "missing HOA harmonic index");
            if (index) {
                const auto& first = std::get<HoaTarget>(result.blocks.front().target);
                if (part.order != first.order || part.degree != first.degree)
                    block_ctx.fail(Kind::unsupported, "order/degree", "changing HOA harmonic within a channel");
            }
        }
        result.all_polar &= std::holds_alternative<AdmPolarState>(block.target);
        result.all_cartesian &= std::holds_alternative<AdmCartesianState>(block.target);
        if (auto* state = std::get_if<AdmPolarState>(&block.target)) {
            result.min_elevation = std::min(result.min_elevation, state->elevation);
            result.max_elevation = std::max(result.max_elevation, state->elevation);
            state->zone_exclusion = read_zones(*bound.document, properties, index, block_ctx);
            if constexpr (std::is_same_v<B, adm::AudioBlockFormatObjects>) {
                // Without a reference screen the programme uses the default one.
                if (value.template get<adm::ScreenRef>().get())
                    state->screen_ref = bound.reference_screen.value_or(AdmScreen{AdmPolarScreen{}});
                state->screen_edge_lock = edge_lock(value.template get<adm::SphericalPosition>());
                if (raw) check_edge_locks(properties, index, state->screen_edge_lock, block_ctx);
            }
        }
        if constexpr (std::is_same_v<B, adm::AudioBlockFormatDirectSpeakers>) {
            auto& speaker = std::get<AdmDirectSpeaker>(block.target);
            if (speaker.cartesian) {
                speaker.screen_edge_lock = edge_lock(value.template get<adm::CartesianSpeakerPosition>());
            } else {
                speaker.screen_edge_lock = edge_lock(value.template get<adm::SphericalSpeakerPosition>());
                // Common definitions supply typed locks without authored AXML attributes.
                if (raw) check_edge_locks(properties, index, speaker.screen_edge_lock, block_ctx);
            }
        }
        if constexpr (std::is_same_v<B, adm::AudioBlockFormatDirectSpeakers>)
            block.label_bytes =
                label_bytes(std::get<AdmDirectSpeaker>(block.target).speaker_labels, frame_metadata_limit);
        const double gain = block_gain(block.target);
        if (!std::isfinite(gain) || gain < 0)
            block_ctx.fail(Kind::unsupported, "gain",
                           "block gain exceeds the finite nonnegative linear amplitude profile");
        if (raw &&
            (raw->rtime.has_value() != raw->duration.has_value() || (typed.size() > 1 && !raw->duration)))
            block_ctx.fail(Kind::invalid, "rtime/duration", "timed blocks require a start and duration");
        if (raw && raw->duration) {
            if (raw->rtime->seconds < Samples{} || raw->duration->seconds < Samples{})
                block_ctx.fail(Kind::invalid, "rtime/duration", "negative block interval");
            block.begin = raw->rtime->seconds * rate;
            block.end = block.begin + raw->duration->seconds * rate;
            if (index && block.begin < *result.blocks.back().end)
                block_ctx.fail(Kind::invalid, "rtime", "authored block overlaps its predecessor");
        }
        block.ramp_end = block.begin;
        if constexpr (std::is_same_v<B, adm::AudioBlockFormatObjects>) {
            const bool jump =
                value.template get<adm::JumpPosition>().template get<adm::JumpPositionFlag>().get();
            const Samples length = jump && raw && raw->interpolation_length
                                       ? raw->interpolation_length->seconds * rate
                                       : Samples{};
            if (length < Samples{} || (block.end && block.begin + length > *block.end))
                block_ctx.fail(Kind::invalid, "jumpPosition/interpolationLength",
                               "jump length outside block interval");
            if (!block.end)
                result.untimed_jump_length = length;
            if (index && block.begin == *result.blocks.back().end) {
                block.ramp_end = jump ? block.begin + length : *block.end;
                if (block.ramp_end > block.begin) {
                    if (block.target.index() != result.blocks.back().target.index())
                        block_ctx.fail(Kind::unsupported, "cartesian",
                                       "object ramp between polar and Cartesian positions");
                    block.from_previous = true;
                }
            }
        }
        if constexpr (std::is_same_v<B, adm::AudioBlockFormatDirectSpeakers>) {
            // BS.2127 renders DirectSpeakers blocks with fixed gains, switching at
            // each start. A block stating jumpPosition (BS.2076-3) takes its
            // meaning: 0 interpolates over the whole block from a contiguous
            // predecessor, 1 over interpolationLength, if any.
            const auto stated = std::find_if(properties.begin(), properties.end(), [&](const SourceProperty* p) {
                return p->block_index == index && !p->attribute && !p->parent_property &&
                       p->path == "audioBlockFormat" && p->local_name == "jumpPosition";
            });
            if (stated != properties.end()) {
                const bool jump = (*stated)->value == "1";
                const Samples length = jump && raw && raw->interpolation_length
                                           ? raw->interpolation_length->seconds * rate
                                           : Samples{};
                if (length < Samples{} || (block.end && block.begin + length > *block.end))
                    block_ctx.fail(Kind::invalid, "jumpPosition/interpolationLength",
                                   "interpolation length outside block interval");
                const auto ramp_end = jump ? block.begin + length : block.end.value_or(block.begin);
                if (index && block.begin == *result.blocks.back().end && ramp_end > block.begin) {
                    if (!same_routing(std::get<AdmDirectSpeaker>(result.blocks.back().target),
                                      std::get<AdmDirectSpeaker>(block.target)))
                        block_ctx.fail(Kind::unsupported, "jumpPosition",
                                       "gain interpolation between different loudspeaker routings");
                    block.from_previous = true;
                    block.ramp_end = ramp_end;
                    result.ramps = true;
                }
            }
        }
        if (index && gain > block_gain(result.blocks[result.loudest].target))
            result.loudest = index;
        result.blocks.push_back(std::move(block));
    }
    return result;
}

HoaNormalization hoa_normalization(const HoaPackParameters& pack, const HoaTarget& block,
                                   const Context& ctx) {
    if (block.screen_ref || pack.screen_ref.value_or(false))
        ctx.fail(Kind::unsupported, "screenRef", "screen-relative HOA");
    if (pack.normalization && block.normalization && pack.normalization != block.normalization)
        ctx.fail(Kind::unsupported, "normalization", "conflicting HOA pack and block normalizations");
    const auto& name = block.normalization ? block.normalization : pack.normalization;
    if (!name || *name == "SN3D") return HoaNormalization::sn3d;
    if (*name == "N3D") return HoaNormalization::n3d;
    if (*name == "FuMa") return HoaNormalization::fuma;
    ctx.fail(Kind::unsupported, "normalization", "unknown HOA normalization");
}

void check_block_end(const BoundItem& item, const std::vector<Block>& blocks, const Samples& rate,
                     const Context& ctx, const SourceElement* source) {
    // Ordered, non-overlapping relative intervals make the last end the maximum.
    if (!blocks.back().end) return;
    const auto& end = *blocks.back().end;
    if (item.duration && end > *item.duration * rate)
        block_context(ctx, source, blocks.size() - 1)
            .fail(Kind::invalid, "duration", "block exceeds its object's authored end");
    for (const auto& ancestor : item.ancestors)
        if (end > (ancestor.end - item.start) * rate)
            block_context(ctx, source, blocks.size() - 1)
                .fail(Kind::invalid, "duration", "block exceeds explicit ancestor " + ancestor.id);
}

// BS.2127-1 section 5.2.7.3 groups one static block per channel. OOA
// permits distinct gain changes within the same exact field coverage.
HoaScene read_hoa_scene(const BoundPresentation& bound, const std::vector<Channel>& channels,
                        std::size_t first, std::size_t& checks, TimelineWindow window) {
    const auto& root = bound.items[first];
    const Samples rate(bound.source.sample_rate);
    const auto origin = root.start * rate;
    const auto begin = Samples(window.begin) - origin;
    auto end = Samples(window.end) - origin;
    if (bound.declared_duration) end = std::min(end, *bound.declared_duration * rate - origin);
    if (root.duration) end = std::min(end, *root.duration * rate);
    std::vector<std::pair<Samples, Samples>> reference, coverage;
    HoaScene scene;
    std::bitset<32 * 32> harmonics;
    for (auto i = first; i < bound.items.size() && bound.items[i].element == root.element; ++i) {
        const auto& item = bound.items[i];
        const auto* source = authored(*bound.document, bound.channels[item.channel_index].id);
        const Context channel{item_path(bound, item), source ? source->where : XmlLocation{}};
        const auto& blocks = channels[item.channel_index].blocks;
        check_block_end(item, blocks, rate, channel, source);
        // Shared channels may occur on many paths. Bound the additional
        // interval comparisons without expanding a scene per path and block.
        if (!charge(checks, blocks.size() - 1))
            channel.fail(Kind::resource_limit, {}, "HOA interval check limit");
        coverage.clear();
        const auto& target = std::get<HoaTarget>(blocks.front().target);
        for (std::size_t j = 0; j < blocks.size(); ++j) {
            const auto ctx = block_context(channel, source, j);
            const auto& block = blocks[j];
            // Compare active intervals before sample rounding. A block of
            // zero duration contributes no coverage, a fractional gap does.
            const auto& from = std::max(block.begin, begin);
            const auto& to = block.end ? std::min(*block.end, end) : end;
            if (from < to) {
                if (!coverage.empty() && coverage.back().second == from)
                    coverage.back().second = to;
                else
                    coverage.emplace_back(from, to);
            }
            const auto& part = std::get<HoaTarget>(block.target);
            if (!std::isfinite(part.gain * item.gain))
                ctx.fail(Kind::unsupported, "gain", "effective amplitude exceeds double");
            const auto normalization = hoa_normalization(*item.hoa, part, ctx);
            const auto& pack_radius = item.hoa->nfc_ref_dist;
            if (pack_radius && part.nfc_ref_dist && pack_radius != part.nfc_ref_dist)
                ctx.fail(Kind::unsupported, "nfcRefDist", "conflicting HOA pack and block radii");
            const auto radius = part.nfc_ref_dist.value_or(pack_radius.value_or(0));
            if (i == first && j == 0) {
                scene.nfc_ref_dist = radius;
                scene.normalization = normalization;
            } else if (scene.nfc_ref_dist != radius)
                ctx.fail(Kind::unsupported, "nfcRefDist", "HOA blocks have different reference radii");
            else if (scene.normalization != normalization)
                ctx.fail(Kind::unsupported, "normalization", "HOA blocks have different normalizations");
        }
        if (i == first)
            reference.swap(coverage);
        else if (coverage != reference)
            channel.fail(Kind::unsupported, "rtime/duration", "HOA components have different active intervals");
        const auto ctx = block_context(channel, source, 0);
        if (scene.normalization == HoaNormalization::fuma && target.order > 3)
            ctx.fail(Kind::unsupported, "order", "FuMa order exceeds 3");
        const auto n = static_cast<int>(target.order);
        const auto acn = n * (n + 1) + target.degree;
        if (harmonics.test(acn))
            ctx.fail(Kind::invalid, "order/degree", "duplicate harmonic in one HOA pack instance");
        harmonics.set(acn);
        scene.components.push_back({item.signal, target.order, target.degree, target.gain * item.gain});
    }
    return scene;
}

Integer ceiling(const Samples& samples) {
    return (samples.numerator() + samples.denominator() - 1) / samples.denominator();
}

std::int64_t clipped_ceiling(const ExactSeconds& samples, std::int64_t limit) {
    return samples >= Samples(limit) ? limit : ceiling(samples).convert_to<std::int64_t>();
}

struct Endpoint {
    std::int64_t sample;
    SampleFraction fraction;
};
Endpoint endpoint(const Samples& absolute, const Context& ctx) {
    const auto at = ceiling(absolute);
    // absolute is reduced. Its complementary remainder shares the denominator.
    if (at > std::numeric_limits<std::int64_t>::max() ||
        absolute.denominator() > std::numeric_limits<std::uint64_t>::max())
        ctx.fail(Kind::unsupported, "time", "absolute ADM ramp endpoint exceeds SceneFrame representation");
    const Integer remainder = at * absolute.denominator() - absolute.numerator();
    return {at.convert_to<std::int64_t>(),
            {remainder.convert_to<std::uint64_t>(), absolute.denominator().convert_to<std::uint64_t>()}};
}

using MatrixWindows = std::map<std::pair<MatrixTimingKey, Samples>, const std::vector<AdmMatrixBlock>*>;

// Only the final S-ADM snapshot has object-relative block times. Each
// Matrix stage keeps its original clock. Delay is applied when reading it.
void compile_matrix_blocks(const BoundPresentation& bound, const BoundItem& item, const MatrixTimingKey& key,
                           const Samples& origin, const Samples& rate, std::size_t& checks,
                           MatrixWindows& windows, std::vector<AdmMatrixBlock>& blocks) {
    const auto found = bound.matrix_timing.find(key);
    if (found == bound.matrix_timing.end()) return; // An untimed row in a timed chain.
    auto [it, fresh] = windows.try_emplace({key, origin}, &blocks);
    if (!fresh) {
        blocks = *it->second;
        return;
    }
    const auto& id = key.first;
    const auto& source = bound.document->elements.at(id);
    const auto& timing = found->second;
    const Context ctx{item_path(bound, item) + "/" + id, source.where};
    if (!charge(checks, timing.size()))
        ctx.fail(Kind::resource_limit, {}, "absolute ramp endpoint check limit");
    blocks.reserve(timing.size());
    std::size_t offset{};
    for (std::size_t i = 0; i < timing.size(); ++i) {
        const auto& block = source.blocks[i];
        const auto& t = timing[i];
        const auto details = block_context(ctx, &source, i);
        const auto start = origin + block.rtime->seconds * rate;
        const auto begin = endpoint(start, details);
        const auto finish = endpoint(start + t.interpolation * rate, details);
        const auto end = endpoint(start + block.duration->seconds * rate, details);
        blocks.push_back({offset, t.term_count,
                          {begin.sample, finish.sample, t.start_gain, t.gain,
                           begin.fraction, finish.fraction},
                          end.sample, end.fraction});
        offset += t.term_count;
    }
}

} // namespace

struct CompiledTimeline::Data {
    BoundPresentation bound;
    TimelineWindow window;
    std::size_t frame_metadata_limit{};
    std::vector<Channel> channels;
    std::vector<ElementTime> times;
};

const BoundPresentation& CompiledTimeline::presentation() const noexcept { return data_->bound; }

bool CompiledTimeline::diffuse() const noexcept {
    for (const auto& channel : data_->channels)
        for (const auto& block : channel.blocks)
            if (std::visit([](const auto& t) {
                    if constexpr (object_state<std::decay_t<decltype(t)>>)
                        return t.diffuse > 0.0;
                    return false;
                }, block.target))
                return true;
    return false;
}

CompiledTimeline compile_timeline(BoundPresentation&& presentation, const TimelineLimits& limits,
                                  LiveHoaIds* live, TimelineWindow window) {
    auto data = std::make_shared<CompiledTimeline::Data>();
    data->bound = std::move(presentation);
    data->frame_metadata_limit = limits.max_frame_metadata_bytes;
    auto& bound = data->bound;
    if (bound.items.size() > limits.max_items)
        throw BindingError(Kind::resource_limit, bound.programme.value_or("presentation"), {},
                           "timeline item limit");
    std::map<std::string, std::vector<const SourceProperty*>> properties;
    std::vector<const BoundItem*> examples(bound.channels.size());
    for (const auto& item : bound.items) {
        if (!examples.at(item.channel_index))
            examples[item.channel_index] = &item;
    }
    for (const auto& channel : bound.channels)
        properties.try_emplace(channel.id);
    for (const auto& p : bound.document->properties) {
        if (p.kind == PropertyKind::processing && p.alternative_id.empty()) {
            auto it = properties.find(p.owner_id);
            if (it != properties.end())
                it->second.push_back(&p);
        }
    }
    if (bound.matrix_block_count > limits.max_blocks)
        throw BindingError(Kind::resource_limit, bound.programme.value_or("presentation"), {},
                           "matrix block limit");
    auto remaining = limits.max_blocks - bound.matrix_block_count;
    for (const auto& channel : bound.channels) {
        const auto* item = examples.at(data->channels.size());
        const auto* source = authored(*bound.document, channel.id);
        Context ctx{item ? item_path(bound, *item) : channel.id, source ? source->where : XmlLocation{}};
        const auto type = channel.definition->get<adm::TypeDescriptor>();
        if (type == adm::TypeDefinition::OBJECTS) {
            if (channel.definition->has<adm::Frequency>())
                ctx.fail(Kind::unsupported, "frequency", "object channel frequency");
            data->channels.push_back(
                read_channel<adm::AudioBlockFormatObjects>(bound, channel, ctx, properties.at(channel.id),
                                                           remaining, limits.max_frame_metadata_bytes));
        } else if (type == adm::TypeDefinition::DIRECT_SPEAKERS) {
            data->channels.push_back(read_channel<adm::AudioBlockFormatDirectSpeakers>(
                bound, channel, ctx, properties.at(channel.id), remaining,
                limits.max_frame_metadata_bytes));
        } else if (type == adm::TypeDefinition::HOA) {
            if (channel.definition->has<adm::Frequency>())
                ctx.fail(Kind::unsupported, "frequency", "HOA channel frequency");
            data->channels.push_back(read_channel<adm::AudioBlockFormatHoa>(
                bound, channel, ctx, properties.at(channel.id), remaining,
                limits.max_frame_metadata_bytes));
        } else
            ctx.fail(Kind::unsupported, "typeDefinition",
                     "channel type outside DirectSpeakers, Objects and HOA");
    }

    const Samples rate(bound.source.sample_rate);
    const auto eof = static_cast<std::int64_t>(bound.readable_frames);
    data->window = {std::min(window.begin, eof), std::min(window.end, eof)};
    // Same channel and origin produce the same absolute ramp endpoints. Check
    // the union of readable intervals once; all such intervals share a start.
    struct Window {
        std::int64_t end;
        const BoundItem* example;
    };
    std::vector<std::map<Samples, Window>> windows(bound.channels.size());
    MatrixWindows matrix_windows;
    auto checks = limits.max_endpoint_checks;
    for (std::size_t i = 0; i < bound.items.size();) {
        auto& item = bound.items[i];
        const auto index = item.channel_index;
        const auto& channel = data->channels[index];
        const auto& blocks = channel.blocks;
        const auto* source = authored(*bound.document, bound.channels[index].id);
        Context ctx{item_path(bound, item), source ? source->where : XmlLocation{}};
        const auto origin = item.start * rate;
        if ((item.offset.polar() && !channel.all_polar) ||
            (item.offset.cartesian() && !channel.all_cartesian))
            ctx.fail(Kind::unsupported, "positionOffset", "offset requires matching Objects coordinates");
        if (channel.min_elevation + item.offset.elevation < -90 ||
            channel.max_elevation + item.offset.elevation > 90)
            ctx.fail(Kind::unsupported, "positionOffset", "shifted elevation outside -90 to 90 degrees");
        if (item.matrix_end) {
            if (item.duration && *item.matrix_end > *item.duration)
                ctx.fail(Kind::invalid, "duration", "matrix exceeds its object's authored end");
            for (const auto& ancestor : item.ancestors)
                if (item.start + *item.matrix_end > ancestor.end)
                    ctx.fail(Kind::invalid, "duration", "matrix exceeds explicit ancestor " + ancestor.id);
            if (!item.matrix_terms.empty()) {
                compile_matrix_blocks(bound, item, item.matrix_timing_key(), origin, rate, checks,
                                      matrix_windows, item.matrix_blocks);
                for (auto& bus : item.matrix_buses)
                    compile_matrix_blocks(bound, item, {bus.channel_id, std::nullopt}, origin, rate, checks,
                                          matrix_windows, bus.matrix_blocks);
            }
        }
        if (!item.hoa) check_block_end(item, blocks, rate, ctx, source);
        if (item.duration && channel.untimed_jump_length > *item.duration * rate)
            block_context(ctx, source, 0)
                .fail(Kind::invalid, "jumpPosition/interpolationLength",
                      "jump length exceeds the untimed block's object duration");
        std::optional<HoaScene> hoa;
        if (item.hoa)
            hoa = read_hoa_scene(bound, data->channels, i, checks, data->window);
        else if (!std::isfinite(block_gain(blocks[channel.loudest].target) * item.gain))
            block_context(ctx, source, channel.loudest)
                .fail(Kind::unsupported, "gain", "effective amplitude exceeds double");
        auto end = item.duration ? clipped_ceiling(origin + *item.duration * rate, eof) : eof;
        data->times.push_back({i, origin, end, std::move(hoa)});
        if (item.hoa) {
            i += data->times.back().hoa->components.size();
            continue;
        }
        ++i;
        if (!std::holds_alternative<AdmDirectSpeaker>(blocks.front().target) || channel.ramps) {
            auto [it, inserted] = windows[index].try_emplace(origin, Window{end, &item});
            if (!inserted && it->second.end < end)
                it->second = {end, &item};
        }
    }
    if (bound.implicit_containment)
        throw *bound.implicit_containment;

    bound.matrix_timing.clear();
    for (std::size_t i = 0; i < windows.size(); ++i) {
        const auto& blocks = data->channels[i].blocks;
        const auto* source = authored(*bound.document, bound.channels[i].id);
        for (const auto& [origin, window] : windows[i]) {
            const Context ctx{item_path(bound, *window.example), source ? source->where : XmlLocation{}};
            for (std::size_t j = 0; j < blocks.size(); ++j) {
                if (!checks)
                    ctx.fail(Kind::resource_limit, {}, "absolute ramp endpoint check limit");
                --checks;
                const auto& block = blocks[j];
                const auto begin = origin + block.begin;
                const auto first = clipped_ceiling(begin, window.end);
                if (first == window.end)
                    break;
                if (block.end && origin + *block.end <= Samples(first))
                    continue;
                // Empty sampled intervals still contributed their targets to
                // the next ramp. They require no public endpoint encoding.
                const auto details = block_context(ctx, source, j);
                endpoint(begin, details);
                endpoint(origin + block.ramp_end, details);
            }
        }
    }
    if (live) {
        // A live full frame can renumber objects or move an unchanged UID
        // to another physical track. Key IIR history by the authored path
        // and UID. Keep these IDs outside the physical and matrix ranges.
        std::map<std::string, ElementId> current;
        for (auto& time : data->times) {
            if (!time.hoa || time.hoa->nfc_ref_dist == 0) continue;
            const auto& first = bound.items[time.item];
            auto path = bound.programme.value_or("");
            const auto append = [&](const PathOccurrence& ref) {
                path += "/" + ref.id + ":" + std::to_string(ref.occurrence);
            };
            if (first.content) append(*first.content);
            for (const auto& object : first.objects) append(object);
            path += "/" + first.pack_path.front() + ":" + std::to_string(first.pack_instance);
            const auto prior = live->packs.find(path);
            const auto id = prior == live->packs.end() ? ElementId(live->next++) : prior->second;
            current.emplace(std::move(path), id);
            for (std::size_t n = 0; n < time.hoa->components.size(); ++n) {
                auto& item = data->bound.items[time.item + n];
                item.element = id;
                if (item.uid) {
                    const auto uid = adm::parseAudioTrackUidId(*item.uid).get<adm::AudioTrackUidIdValue>().get();
                    item.signal = SignalId((std::uint64_t{1} << 32) | uid);
                    time.hoa->components[n].signal = item.signal;
                }
            }
        }
        live->packs = std::move(current);
    }
    return CompiledTimeline(std::move(data));
}

std::int64_t CompiledTimeline::first_active_sample(const BoundItem& item, std::int64_t begin, std::int64_t end) const {
    const auto rate = data_->bound.source.sample_rate;
    const Samples origin = item.start * rate;
    const auto stop = item.duration ? clipped_ceiling(origin + *item.duration * rate, end) : end;
    if (begin >= stop) return end;
    const auto& blocks = data_->channels[item.channel_index].blocks;
    const auto first = std::partition_point(blocks.begin(), blocks.end(), [&](const Block& b) {
        return b.end && origin + *b.end <= Samples(begin);
    });
    for (auto it = first; it != blocks.end(); ++it) {
        const auto at = std::max(begin, clipped_ceiling(origin + it->begin, stop));
        if (at == stop) break;
        if (!it->end || Samples(at) < origin + *it->end) return at;
    }
    return end;
}

PlannedFrame CompiledTimeline::plan_frame(std::int64_t start, std::uint32_t max_frames) const {
    const auto& bound = data_->bound;
    const auto eof = data_->window.end;
    if (start < data_->window.begin || start > eof || max_frames == 0)
        throw std::invalid_argument("invalid ADM frame interval");
    PlannedFrame plan;
    struct ActiveBlock {
        const ElementTime* time;
        const Block* block;
    };
    std::vector<ActiveBlock> active;
    auto remaining_metadata = data_->frame_metadata_limit;
    auto end = start + std::min<std::int64_t>(max_frames, eof - start);
    if (start == end)
        return plan;
    for (const auto& time : data_->times) {
        const auto& item = bound.items[time.item];
        if (start >= time.end)
            continue;
        const auto& blocks = data_->channels[item.channel_index].blocks;
        const auto relative = Samples(start) - time.origin;
        auto next = std::ranges::upper_bound(blocks, relative, {}, &Block::begin);
        if (next != blocks.end() && time.origin + next->begin < Samples(time.end))
            end = clipped_ceiling(time.origin + next->begin, end);
        if (next == blocks.begin())
            continue;
        auto current = std::prev(next);
        if (current->end && relative >= *current->end)
            continue;
        end = std::min(end, time.end);
        if (current->end)
            end = clipped_ceiling(time.origin + *current->end, end);
        bool fits = true;
        if (time.hoa) {
            const auto& components = time.hoa->components;
            fits = charge(remaining_metadata, sizeof(components)) &&
                   charge(remaining_metadata, components.size() * sizeof(HoaComponent));
        } else if (std::holds_alternative<AdmDirectSpeaker>(current->target)) {
            fits = current->label_bytes && charge(remaining_metadata, *current->label_bytes) &&
                   (!item.common_pack_id || (charge(remaining_metadata, sizeof(item.common_pack_id)) &&
                                             charge(remaining_metadata, item.common_pack_id->size() + 1)));
        }
        if (!fits) {
            const auto* source = authored(*bound.document, bound.channels[item.channel_index].id);
            block_context({item_path(bound, item), source ? source->where : XmlLocation{}}, source,
                          current - blocks.begin())
                .fail(Kind::resource_limit, {}, "frame metadata byte limit");
        }
        active.push_back({&time, &*current});
    }

    // The entire active set fits before any variable-length metadata is copied.
    plan.elements.reserve(active.size());
    for (const auto& [slot, current] : active) {
        const auto& time = *slot;
        const auto& item = bound.items[time.item];
        if (time.hoa) {
            // Equal coverage guarantees an active block for every slot.
            // Keep the basis intact and split at the earliest gain change.
            auto scene = *time.hoa;
            const auto relative = Samples(start) - time.origin;
            for (std::size_t j = 0; j < scene.components.size(); ++j) {
                const auto& part = bound.items[time.item + j];
                const auto& blocks = data_->channels[part.channel_index].blocks;
                if (blocks.size() == 1) continue; // The compiled scene already holds this gain.
                const auto& block = j ? *std::prev(std::ranges::upper_bound(blocks, relative, {}, &Block::begin))
                                      : *current;
                if (j) end = clipped_ceiling(time.origin + *block.end, end);
                scene.components[j].gain = std::get<HoaTarget>(block.target).gain * part.gain;
            }
            plan.elements.push_back({item.element, std::move(scene)});
        } else if (!std::holds_alternative<AdmDirectSpeaker>(current->target)) {
            const auto begin = endpoint(time.origin + current->begin, {});
            const auto finish = endpoint(time.origin + current->ramp_end, {});
            std::visit([&](const auto& last) {
                using State = std::decay_t<decltype(last)>;
                if constexpr (object_state<State>) {
                    // A positive ramp may start from a predecessor with no integer samples.
                    const auto* first = current->from_previous ? std::prev(current) : current;
                    plan.elements.push_back(
                        {item.element, MonoObject{item.signal,
                                                  AdmRamp<State>{begin.sample, finish.sample,
                                                                 object_target<State>(first->target, item),
                                                                 object_target<State>(current->target, item),
                                                                 begin.fraction, finish.fraction},
                                                  {}}});
                }
            }, current->target);
        } else {
            auto speaker = std::get<AdmDirectSpeaker>(current->target);
            speaker.signal = item.signal;
            speaker.common_pack_id = item.common_pack_id;
            speaker.gain *= item.gain;
            if (current->from_previous) {
                // The original predecessor may have occupied no integer samples.
                const auto begin = endpoint(time.origin + current->begin, {});
                const auto finish = endpoint(time.origin + current->ramp_end, {});
                const double first = std::get<AdmDirectSpeaker>(std::prev(current)->target).gain * item.gain;
                speaker.gain_ramp =
                    AdmGainRamp{begin.sample, finish.sample, first, speaker.gain, begin.fraction, finish.fraction};
            }
            plan.elements.push_back({item.element, std::move(speaker)});
        }
    }
    plan.sample_count = static_cast<std::uint32_t>(end - start);
    return plan;
}

} // namespace ooa::adm_detail
