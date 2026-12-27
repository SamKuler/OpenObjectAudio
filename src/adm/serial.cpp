// SPDX-License-Identifier: Apache-2.0
#include "ooa/adm_serial.hpp"

#include "reader_detail.hpp"
#include "serial_delivery.hpp"
#include "serial_buffer.hpp"
#include "serial_header.hpp"
#include "xml_arena.hpp"
#include "xml_tree.hpp"

#include <algorithm>
#include <boost/uuid/uuid_io.hpp>
#include <cctype>
#include <charconv>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace ooa {
namespace {

using namespace adm_detail;
using Integer = boost::multiprecision::cpp_int;

constexpr std::string_view adm_uri = "urn:metadata-schema:adm";
constexpr std::string_view xml_uri = "http://www.w3.org/XML/1998/namespace";
constexpr std::string_view default_version = "ITU-R_BS.2076-2";

[[noreturn]] void fail(AdmErrorKind kind, AdmStage stage, std::string message, XmlLocation where = {}) {
    AdmDiagnostic diagnostic{kind, stage, std::move(message), std::nullopt, {}, {}, {}, where.chna_row};
    if (where.line != 0) {
        diagnostic.byte_offset = where.byte;
        diagnostic.xml_line = where.line;
        diagnostic.xml_column = where.column;
    }
    throw AdmReaderError(std::move(diagnostic));
}

[[noreturn]] void invalid(const XmlTreeNode& node, const std::string& message) {
    throw XmlError(XmlErrorKind::invalid, node.where, message);
}

[[noreturn]] void unsupported(const XmlTreeNode& node, const std::string& message) {
    throw XmlError(XmlErrorKind::unsupported, node.where, message);
}

std::string_view trim(std::string_view text) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
    while (!text.empty() && space(text.front()))
        text.remove_prefix(1);
    while (!text.empty() && space(text.back()))
        text.remove_suffix(1);
    return text;
}

std::string key(std::string_view id) {
    std::string out(trim(id));
    for (auto& c : out)
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

std::optional<std::uint64_t> integer(std::string_view text) {
    text = trim(text);
    std::uint64_t value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc{} || end != text.data() + text.size())
        return std::nullopt;
    return value;
}

bool hex_digits(std::string_view text) {
    return std::all_of(text.begin(), text.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)); });
}

// The ID attribute of each element type the state tracks by identity.
const char* id_attribute(std::string_view local) {
    static constexpr std::pair<std::string_view, const char*> ids[] = {
        {"audioProgramme", "audioProgrammeID"},     {"audioContent", "audioContentID"},
        {"audioObject", "audioObjectID"},           {"audioPackFormat", "audioPackFormatID"},
        {"audioChannelFormat", "audioChannelFormatID"}, {"audioStreamFormat", "audioStreamFormatID"},
        {"audioTrackFormat", "audioTrackFormatID"}, {"audioTrackUID", "UID"}};
    for (const auto& [name, attribute] : ids)
        if (name == local)
            return attribute;
    return nullptr;
}

// Frame structure elements share the frame's namespace. Attributes in other
// namespaces are ignored; unknown unqualified ones are unsupported.
void check_attributes(const XmlTreeNode& node, std::initializer_list<std::string_view> known) {
    for (const auto& [name, value] : node.attributes) {
        if (name.find(xml_name_separator) != std::string::npos)
            continue;
        if (std::find(known.begin(), known.end(), name) == known.end())
            unsupported(node, "unsupported attribute " + name + " on " + node.local);
    }
}

const std::string& required(const XmlTreeNode& node, std::string_view name) {
    const auto* value = node.attribute(name);
    if (!value)
        invalid(node, node.local + " lacks " + std::string(name));
    return *value;
}

struct Track {
    std::uint32_t index;
    std::string uid;
    bool expired{};
};

struct Transport {
    std::optional<std::string> id;
    std::vector<Track> tracks;
    bool multiple_interfaces{};
};

// Flatten once at the binding boundary. Track numbers are one-based on
// each interface, while the signal IDs of the combined scene are global.
struct TransportLayout {
    std::map<std::string, std::size_t> indices;
    std::vector<std::uint32_t> offsets;

    explicit TransportLayout(AdmSerialOptions& options) {
        auto& layouts = options.transports;
        if (layouts.empty()) return;
        if (layouts.size() < 2 || options.transport_id)
            fail(AdmErrorKind::invalid_argument, AdmStage::reader, "select either one transport or a group of interfaces");
        std::uint32_t total{};
        for (auto& layout : layouts) {
            layout.id = key(layout.id);
            if (layout.id.empty() || !layout.channels || !indices.emplace(layout.id, offsets.size()).second)
                fail(AdmErrorKind::invalid_argument, AdmStage::reader, "each transport needs a unique ID and PCM tracks");
            if (layout.channels > UINT16_MAX - total)
                fail(AdmErrorKind::resource_limit, AdmStage::reader, "combined PCM exceeds the physical track range");
            offsets.push_back(total);
            total += layout.channels;
        }
        if (options.channels && options.channels != total)
            fail(AdmErrorKind::invalid_argument, AdmStage::reader, "transport widths differ from the PCM channel count");
        options.channels = total;
    }

    std::size_t owner(std::uint32_t track) const {
        return static_cast<std::size_t>(std::lower_bound(offsets.begin(), offsets.end(), track) - offsets.begin() - 1);
    }
};

struct Frame {
    AdmSerialFrameHeader header;
    ExactSeconds start, duration;
    bool local{}; // timeReference local
    bool contiguous{}; // With the last frame that delivered PCM.
    std::optional<Transport> transport;
    std::vector<XmlTreeNode> declarations;
    const XmlTreeNode* afe{};
    // A divided frame's combined chunks, consumed by apply() in place of afe.
    std::optional<XmlTreeNode> combined;
};

std::vector<Track> read_transport(const XmlTreeNode& node, const std::string& uri, std::uint32_t channels) {
    check_attributes(node, {"transportID", "transportName", "numTracks", "numIDs"});
    std::vector<Track> transport;
    std::set<std::string> uids;
    std::set<std::uint32_t> ids;
    std::size_t tracks = 0;
    for (const auto& track : node.children) {
        if (track.uri != uri)
            continue;
        if (track.local != "audioTrack")
            unsupported(track, "unsupported " + track.local + " in transportTrackFormat");
        check_attributes(track, {"trackID", "formatLabel", "formatDefinition"});
        const auto id = integer(required(track, "trackID"));
        if (!id || *id == 0 || *id > std::numeric_limits<std::uint32_t>::max())
            invalid(track, "invalid trackID");
        if (!ids.insert(static_cast<std::uint32_t>(*id)).second)
            invalid(track, "duplicate trackID");
        if (*id > channels)
            invalid(track, "trackID outside the PCM tracks");
        if (const auto* label = track.attribute("formatLabel"); label && trim(*label) != "0001")
            unsupported(track, "audioTrack is not PCM");
        if (const auto* definition = track.attribute("formatDefinition"); definition && trim(*definition) != "PCM")
            unsupported(track, "audioTrack is not PCM");
        ++tracks;
        for (const auto& ref : track.children) {
            if (ref.uri != uri)
                continue;
            if (ref.local != "audioTrackUIDRef")
                unsupported(ref, "unsupported " + ref.local + " in audioTrack");
            check_attributes(ref, {});
            if (!ref.children.empty())
                invalid(ref, "audioTrackUIDRef contains child elements");
            auto uid = key(canonical_adm_id(ref.local, ref.text, ref.where));
            if (!uids.insert(uid).second)
                invalid(ref, "duplicate audioTrackUID " + uid + " in transport");
            transport.push_back({static_cast<std::uint32_t>(*id), std::move(uid)});
        }
    }
    if (const auto* count = node.attribute("numTracks"); count && integer(*count) != tracks)
        invalid(node, "numTracks disagrees with audioTrack elements");
    if (const auto* count = node.attribute("numIDs"); count && integer(*count) != transport.size())
        invalid(node, "numIDs disagrees with audioTrackUIDRef elements");
    return transport;
}

// FF_ and eight hexadecimal digits (eleven in BS.2125-0), plus _zz, the
// two-digit hexadecimal chunk index from one, on a divided frame's chunk
// (BS.2125-1 A1.5.1).
std::uint64_t frame_counter(const XmlTreeNode& node, std::string_view id, std::optional<std::uint32_t>& chunk) {
    id = trim(id);
    if (!id.starts_with("FF_"))
        invalid(node, "invalid frameFormatID");
    id.remove_prefix(3);
    if (id.size() > 3 && id[id.size() - 3] == '_' && hex_digits(id.substr(id.size() - 2))) {
        unsigned index{};
        std::from_chars(id.data() + id.size() - 2, id.data() + id.size(), index, 16);
        if (index == 0)
            invalid(node, "chunk index 00 in frameFormatID");
        chunk = index;
        id.remove_suffix(3);
    }
    std::uint64_t counter{};
    if ((id.size() != 8 && id.size() != 11) || !hex_digits(id) ||
        std::from_chars(id.data(), id.data() + id.size(), counter, 16).ec != std::errc{} || counter == 0)
        invalid(node, "invalid frameFormatID");
    return counter;
}

// The element types chunkAdmElement may name (BS.2125-1 Table 12).
bool adm_element_name(std::string_view name) {
    return id_attribute(name) || name == "audioBlockFormat";
}

// Inventory describes authored interfaces. Only the chosen one must be
// PCM and fit the supplied audio tracks.
AdmTransportInfo describe_transport(const XmlTreeNode& node) {
    AdmTransportInfo info;
    info.id = trim(required(node, "transportID"));
    if (const auto* name = node.attribute("transportName")) info.name = *name;
    for (const auto& track : node.children) {
        if (track.uri != node.uri || track.local != "audioTrack") continue;
        ++info.track_count;
        for (const auto& ref : track.children)
            if (ref.uri == node.uri && ref.local == "audioTrackUIDRef") ++info.uid_count;
    }
    return info;
}

Frame read_frame(XmlTreeNode& root, const XmlLimits& limits) {
    if (root.local != "frame" || (!root.uri.empty() && root.uri != adm_uri))
        unsupported(root, "document is not an S-ADM frame");
    check_attributes(root, {"version"});
    if (const auto* version = root.attribute("version")) {
        const auto v = trim(*version);
        if (v != "ITU-R_BS.2125-0" && v != "ITU-R_BS.2125-1")
            unsupported(root, "unsupported S-ADM version " + std::string(v));
    }
    const auto& uri = root.uri;
    XmlTreeNode* header{};
    Frame frame;
    for (auto& child : root.children) {
        if (child.local == "audioFormatExtended" && child.uri != uri) {
            if (frame.afe)
                invalid(child, "multiple audioFormatExtended elements");
            frame.afe = &child;
            continue;
        }
        if (child.uri != uri)
            continue;
        if (child.local == "frameHeader") {
            if (header)
                invalid(child, "multiple frameHeader elements");
            header = &child;
        } else if (child.local == "audioFormatExtended" || child.local == "coreMetadata") {
            if (frame.afe)
                invalid(child, "multiple audioFormatExtended elements");
            const XmlTreeNode* afe = &child;
            if (child.local == "coreMetadata") {
                const auto in = [&](const XmlTreeNode& parent, std::string_view name) -> const XmlTreeNode* {
                    const XmlTreeNode* found{};
                    for (const auto& n : parent.children)
                        if (n.local == name) {
                            if (found)
                                invalid(n, "multiple " + n.local + " elements");
                            found = &n;
                        }
                    return found;
                };
                const auto* format = in(child, "format");
                afe = format ? in(*format, "audioFormatExtended") : nullptr;
                if (!afe)
                    invalid(child, "coreMetadata lacks format/audioFormatExtended");
            }
            frame.afe = afe;
        } else {
            unsupported(child, "unsupported " + child.local + " in frame");
        }
    }
    if (!header)
        invalid(root, "frame lacks frameHeader");
    if (frame.afe && !frame.afe->uri.empty() && frame.afe->uri != adm_uri &&
        !frame.afe->uri.starts_with("urn:ebu:metadata-schema:ebuCore"))
        unsupported(*frame.afe, "audioFormatExtended in an unknown namespace");

    check_attributes(*header, {});
    const XmlTreeNode* format{};
    std::set<std::string> ids;
    for (auto& child : header->children) {
        if (child.uri != uri || child.local == "profileList")
            continue;
        if (child.local == "frameFormat") {
            if (format)
                invalid(child, "multiple frameFormat elements");
            format = &child;
        } else if (child.local == "transportTrackFormat") {
            const auto id = key(required(child, "transportID"));
            if (id.empty() || !ids.insert(id).second)
                invalid(child, "empty or duplicate transportID");
            frame.declarations.push_back(std::move(child));
        } else {
            unsupported(child, "unsupported " + child.local + " in frameHeader");
        }
    }
    if (!format)
        invalid(*header, "frameHeader lacks frameFormat");
    check_attributes(*format, {"frameFormatID", "start", "duration", "type", "timeReference", "flowID",
                               "countToFull", "numMetadataChunks", "countToSameChunk"});
    auto& h = frame.header;
    h.frame_format_id = trim(required(*format, "frameFormatID"));
    h.counter = frame_counter(*format, h.frame_format_id, h.chunk);
    const auto type = trim(required(*format, "type"));
    if (type == "header")
        h.type = AdmSerialFrameType::header;
    else if (type == "full")
        h.type = AdmSerialFrameType::full;
    else if (type == "intermediate")
        h.type = AdmSerialFrameType::intermediate;
    else if (type == "divided")
        h.type = AdmSerialFrameType::divided;
    else if (type == "all")
        h.type = AdmSerialFrameType::all;
    else
        invalid(*format, "invalid frame type");
    const bool divided = h.type == AdmSerialFrameType::divided;
    if (divided != h.chunk.has_value())
        invalid(*format, divided ? "a divided frame's frameFormatID lacks its chunk index"
                                 : "a chunk index on a frame that is not divided");
    if (const auto* reference = format->attribute("timeReference")) {
        const auto value = trim(*reference);
        if (value == "local")
            h.time_reference = AdmSerialTimeReference::local;
        else if (value != "total")
            invalid(*format, "invalid timeReference");
    }
    frame.local = h.time_reference == AdmSerialTimeReference::local;
    if (const auto* flow = format->attribute("flowID"))
        h.flow_id = std::string(trim(*flow));
    if (const auto* count = format->attribute("countToFull")) {
        // BS.2125-1 Table 10 covers the other four types.
        if (divided)
            invalid(*format, "countToFull on a divided frame");
        h.count_to_full = integer(*count);
        if (!h.count_to_full)
            invalid(*format, "invalid countToFull");
    }
    // Table 11: numMetadataChunks (required) and countToSameChunk belong to
    // divided frames. A frame has at least two chunks, at most 255 by zz.
    for (const char* name : {"numMetadataChunks", "countToSameChunk"})
        if (const auto* count = format->attribute(name); count && !divided)
            invalid(*format, std::string(name) + " on a frame that is not divided");
    if (divided) {
        const auto chunks = integer(required(*format, "numMetadataChunks"));
        if (!chunks || *chunks < 2 || *chunks > 255)
            invalid(*format, "invalid numMetadataChunks");
        h.chunk_count = static_cast<std::uint32_t>(*chunks);
        if (*h.chunk > h.chunk_count)
            invalid(*format, "chunk index beyond numMetadataChunks");
        if (const auto* count = format->attribute("countToSameChunk")) {
            h.count_to_same_chunk = integer(*count);
            if (!h.count_to_same_chunk || *h.count_to_same_chunk == 0)
                invalid(*format, "invalid countToSameChunk");
        }
    }
    h.start = required(*format, "start");
    h.duration = required(*format, "duration");
    frame.start = parse_frame_time(trim(h.start), false, limits, format->where);
    frame.duration = parse_frame_time(trim(h.duration), true, limits, format->where);
    if (frame.duration <= ExactSeconds{})
        invalid(*format, "frame duration must be positive");

    std::set<std::string> changed;
    for (const auto& child : format->children) {
        if (child.uri != uri)
            continue;
        if (child.local == "chunkAdmElement" && divided) {
            check_attributes(child, {});
            const auto name = trim(child.text);
            if (!child.children.empty() || !adm_element_name(name))
                invalid(child, "chunkAdmElement must name an ADM element type");
            h.chunk_elements.emplace_back(name);
            continue;
        }
        if (child.local != "changedIDs")
            unsupported(child, "unsupported " + child.local + " in frameFormat");
        check_attributes(child, {});
        for (const auto& ref : child.children) {
            if (ref.uri != uri)
                continue;
            if (!ref.local.ends_with("Ref"))
                unsupported(ref, "unsupported " + ref.local + " in changedIDs");
            check_attributes(ref, {"status"});
            const auto status = trim(required(ref, "status"));
            AdmSerialChange change{std::string(trim(ref.text)), {}};
            if (status == "new")
                change.status = AdmSerialChangeStatus::added;
            else if (status == "changed")
                change.status = AdmSerialChangeStatus::changed;
            else if (status == "extended")
                change.status = AdmSerialChangeStatus::extended;
            else if (status == "expired")
                change.status = AdmSerialChangeStatus::expired;
            else
                invalid(ref, "invalid changedIDs status");
            const auto id = canonical_adm_id(ref.local, change.id, ref.where);
            if (!ref.children.empty() || !changed.insert(id).second)
                invalid(ref, "invalid or duplicate changedIDs reference");
            h.changes.push_back(std::move(change));
        }
    }
    return frame;
}

// Gives the ADM namespace one spelling so frames may use any accepted one.
void canonical_namespace(XmlTreeNode& node, const std::string& uri) {
    if (node.uri == uri)
        node.uri = adm_uri;
    for (auto& child : node.children)
        canonical_namespace(child, uri);
}

struct Block {
    std::string key;
    std::optional<ExactSeconds> rtime;
    XmlTreeNode node;
    // Under timeReference local: the block start on the frame time base,
    // frame start plus lstart. rtime and the rtime attribute follow from it
    // for the programme and object clocks the block is bound to.
    std::optional<ExactSeconds> frame_time;
};

bool earlier(const Block& a, const Block& b) {
    return a.frame_time && b.frame_time ? *a.frame_time < *b.frame_time : a.rtime < b.rtime;
}

struct Channel {
    XmlTreeNode shell; // The channel without its blocks.
    std::vector<Block> blocks;
    std::optional<XmlTreeNode> initial; // initializeBlock="1"
    bool started{}; // At least one owner has reached the first block.
};

struct State {
    std::vector<std::pair<std::string, std::string>> afe_attributes;
    std::map<std::string, XmlTreeNode> elements; // Keyed, except channels.
    std::map<std::string, Channel> channels;
    std::vector<XmlTreeNode> others; // Unkeyed children of audioFormatExtended.
    // An explicitly empty transport withdraws the tracks. An absent one
    // permits a BW64 file to supply the mapping for its current UIDs.
    std::optional<Transport> transport;

    unsigned version() const {
        // Other spellings are reported when the accumulated document is parsed.
        for (const auto& [name, value] : afe_attributes)
            if (const auto v = trim(value); name == "version" && !v.empty() && v.back() >= '0' && v.back() <= '9')
                return static_cast<unsigned>(v.back() - '0');
        return 2;
    }
};

std::optional<ExactSeconds> node_time(const XmlTreeNode& node, std::string_view name, unsigned version,
                                      const XmlLimits& limits) {
    const auto* text = node.attribute(name);
    if (!text)
        return std::nullopt;
    return parse_source_time(trim(*text), false, version, limits, node.where).seconds;
}

void set_attribute(XmlTreeNode& node, std::string_view name, std::string value) {
    for (auto& [key, old] : node.attributes)
        if (key == name) {
            old = std::move(value);
            return;
        }
    node.attributes.emplace_back(name, std::move(value));
}

// An ADM time in the long form a document carries. Fractions that are not
// decimal use the S form, which needs BS.2076-2.
std::string adm_time(const ExactSeconds& seconds, unsigned version, const XmlTreeNode& node) {
    const auto whole = Integer(seconds.numerator() / seconds.denominator());
    const auto hours = whole / 3600;
    if (seconds < ExactSeconds{} || hours > 99)
        unsupported(node, "block time outside the hh:mm:ss range");
    const auto rest = seconds - ExactSeconds(whole);
    Integer power = 100000;
    unsigned digits = 5;
    while (power % rest.denominator() != 0 && digits < 24) {
        power *= 10;
        ++digits;
    }
    const auto pad = [](const Integer& value, std::size_t width) {
        auto text = value.str();
        return std::string(width > text.size() ? width - text.size() : 0, '0') + text;
    };
    auto text = pad(hours, 2) + ":" + pad(whole / 60 % 60, 2) + ":" + pad(whole % 60, 2) + ".";
    if (power % rest.denominator() == 0)
        return text + pad(rest.numerator() * (power / rest.denominator()), digits);
    if (version < 2)
        unsupported(node, "a non-decimal block time needs BS.2076-2 or later");
    const auto denominator = rest.denominator().str();
    return text + pad(rest.numerator(), denominator.size()) + "S" + denominator;
}

// lstart and lduration accept the short forms of BS.2125-1 Table 18, and
// lstart may be negative: a block that began before the frame.
ExactSeconds frame_offset(std::string_view text, bool signed_value, const XmlLimits& limits,
                          const XmlTreeNode& node) {
    text = trim(text);
    const bool negative = signed_value && text.starts_with('-');
    if (negative)
        text.remove_prefix(1);
    const auto value = parse_frame_time(text, true, limits, node.where);
    return negative ? -value : value;
}

// Renames an attribute in place, keeping the authored order, and returns the
// old value. An empty name removes it.
std::optional<std::string> take_attribute(XmlTreeNode& node, std::string_view name, std::string_view as = {}) {
    const auto found = std::find_if(node.attributes.begin(), node.attributes.end(),
                                    [&](const auto& a) { return a.first == name; });
    if (found == node.attributes.end())
        return std::nullopt;
    auto value = std::move(found->second);
    if (as.empty())
        node.attributes.erase(found);
    else
        found->first = std::string(as);
    return value;
}

Channel split_channel(XmlTreeNode node, const std::string& owner, const State& state, const Frame& frame,
                      const XmlLimits& limits) {
    Channel channel;
    std::set<std::string> ids;
    auto children = std::move(node.children);
    node.children.clear();
    for (auto& child : children) {
        if (child.uri != adm_uri || child.local != "audioBlockFormat") {
            node.children.push_back(std::move(child));
            continue;
        }
        const auto& raw = required(child, "audioBlockFormatID");
        auto id = key(canonical_adm_id(child.local, raw, child.where));
        if (id.substr(3, 8) != owner.substr(3) || !ids.insert(id).second)
            invalid(child, "duplicate or mismatched audioBlockFormatID " + id);
        if (frame.local && (child.attribute("rtime") || child.attribute("duration")))
            invalid(child, "timeReference local uses lstart and lduration in place of rtime and duration");
        if (!frame.local && (child.attribute("lstart") || child.attribute("lduration")))
            invalid(child, "lstart and lduration require timeReference local");
        const auto flag = std::find_if(child.attributes.begin(), child.attributes.end(),
                                       [](const auto& a) { return a.first == "initializeBlock"; });
        if (flag != child.attributes.end()) {
            const auto value = trim(flag->second);
            if (value != "0" && value != "1")
                invalid(child, "initializeBlock requires 0 or 1");
            const bool initial = value == "1";
            child.attributes.erase(flag);
            if (initial && frame.local) {
                // The initialiser has no duration (BS.2125-1 A1.4.9). Its
                // time is that of the first block, as under total.
                if (child.attribute("lduration"))
                    invalid(child, "an initialization block cannot have lduration");
                take_attribute(child, "lstart");
            }
            if (initial) {
                if (channel.initial)
                    invalid(child, "duplicate initialization block");
                channel.initial = std::move(child);
                continue;
            }
        }
        if (id.ends_with("_00000000"))
            invalid(child, "zero block counter outside an initialization block");
        if (!frame.local) {
            auto start = node_time(child, "rtime", state.version(), limits);
            channel.blocks.push_back({std::move(id), std::move(start), std::move(child), std::nullopt});
            continue;
        }
        std::optional<ExactSeconds> start;
        // rtime takes lstart's place; its value depends on the binding.
        if (const auto lstart = take_attribute(child, "lstart", "rtime"))
            start = frame.start + frame_offset(*lstart, true, limits, child);
        if (const auto lduration = take_attribute(child, "lduration", "duration")) {
            const auto length = frame_offset(*lduration, false, limits, child);
            set_attribute(child, "duration", adm_time(length, state.version(), child));
        }
        channel.blocks.push_back({std::move(id), start, std::move(child), start});
    }
    channel.shell = std::move(node);
    return channel;
}

// A partial update replaces individual authored blocks. An initialization
// value belongs to the first block received, even when that block spans frames.
void extend(Channel& channel, Channel incoming) {
    if (!incoming.shell.children.empty())
        channel.shell = std::move(incoming.shell);
    else
        channel.shell.attributes = std::move(incoming.shell.attributes);
    if (incoming.initial && !channel.started)
        channel.initial = std::move(incoming.initial);
    std::map<std::string, std::size_t> indices;
    for (std::size_t i = 0; i < channel.blocks.size(); ++i)
        indices.emplace(channel.blocks[i].key, i);
    for (auto& block : incoming.blocks) {
        if (const auto same = indices.find(block.key); same != indices.end())
            channel.blocks[same->second] = std::move(block);
        else
            channel.blocks.push_back(std::move(block));
    }
}

void apply(State& state, Frame& frame, const XmlLimits& limits,
           std::vector<std::string>* programme_order = nullptr) {
    if (frame.afe) {
        XmlTreeNode afe = frame.combined ? std::move(*frame.combined) : *frame.afe;
        frame.combined.reset();
        if (!trim(afe.text).empty())
            invalid(afe, "unexpected text in audioFormatExtended");
        canonical_namespace(afe, frame.afe->uri);
        if (!afe.attributes.empty())
            state.afe_attributes = std::move(afe.attributes);
        // Unkeyed children, such as tagList, replace those of the same name.
        std::set<std::pair<std::string, std::string>> fresh;
        std::set<std::string> defined;
        for (auto& child : afe.children) {
            const auto* attribute = child.uri == adm_uri ? id_attribute(child.local) : nullptr;
            if (!attribute) {
                if (fresh.emplace(child.uri, child.local).second)
                    std::erase_if(state.others, [&](const XmlTreeNode& n) {
                        return n.uri == child.uri && n.local == child.local;
                    });
                state.others.push_back(std::move(child));
                continue;
            }
            auto id = key(canonical_adm_id(child.local, required(child, attribute), child.where));
            if (!defined.insert(id).second)
                invalid(child, "duplicate ADM ID " + id);
            if (programme_order && child.local == "audioProgramme")
                programme_order->push_back(id);
            if (child.local == "audioChannelFormat") {
                auto incoming = split_channel(std::move(child), id, state, frame, limits);
                auto [it, inserted] = state.channels.try_emplace(id, std::move(incoming));
                if (!inserted)
                    extend(it->second, std::move(incoming));
                auto& blocks = it->second.blocks;
                std::stable_sort(blocks.begin(), blocks.end(), earlier);
            } else {
                state.elements.insert_or_assign(std::move(id), std::move(child));
            }
        }
    }
    std::set<std::string> expired;
    if (state.transport)
        for (const auto& track : state.transport->tracks)
            if (track.expired)
                expired.insert(track.uid);
    if (frame.transport)
        state.transport = std::move(*frame.transport);
    for (const auto& change : frame.header.changes) {
        if (change.status != AdmSerialChangeStatus::expired)
            continue;
        const auto id = key(change.id);
        state.elements.erase(id);
        state.channels.erase(id);
        if (id.starts_with("ATU_"))
            expired.insert(id);
    }
    // Keep expiration only for UIDs still referenced by the selected
    // transport, until their definitions are reintroduced.
    if (state.transport)
        for (auto& track : state.transport->tracks)
            track.expired = expired.contains(track.uid) && !state.elements.contains(track.uid);
}

std::string escape(std::string_view text, bool attribute) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        switch (c) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += attribute ? "&quot;" : "\""; break;
        case '\r': out += "&#13;"; break;
        case '\n': out += attribute ? "&#10;" : "\n"; break;
        case '\t': out += attribute ? "&#9;" : "\t"; break;
        default: out += c;
        }
    }
    return out;
}

struct Writer {
    std::string out;
    std::size_t limit;

    void put(std::string_view text) {
        if (text.size() > limit - out.size())
            throw XmlError(XmlErrorKind::resource_limit, {}, "accumulated S-ADM AXML byte budget");
        out += text;
    }

    // Every element is written unprefixed, declaring the default namespace
    // where it changes. Qualified attributes take local prefixes.
    void start(const XmlTreeNode& node, std::string_view scope,
               const std::vector<std::pair<std::string, std::string>>& attributes) {
        put("<");
        put(node.local);
        if (node.uri != scope) {
            put(" xmlns=\"");
            put(escape(node.uri, true));
            put("\"");
        }
        std::size_t prefixes = 0;
        for (const auto& [name, value] : attributes) {
            const auto split = name.find(xml_name_separator);
            put(" ");
            if (split == std::string::npos) {
                put(name);
            } else if (std::string_view(name).substr(0, split) == xml_uri) {
                put("xml:");
                put(std::string_view(name).substr(split + 1));
            } else {
                const auto prefix = "a" + std::to_string(prefixes++);
                put("xmlns:" + prefix + "=\"");
                put(escape(std::string_view(name).substr(0, split), true));
                put("\" " + prefix + ":");
                put(std::string_view(name).substr(split + 1));
            }
            put("=\"");
            put(escape(value, true));
            put("\"");
        }
        put(">");
    }

    void element(const XmlTreeNode& node, std::string_view scope) {
        start(node, scope, node.attributes);
        if (node.children.empty() || !trim(node.text).empty())
            put(escape(node.text, false));
        for (const auto& child : node.children)
            element(child, node.uri);
        put("</");
        put(node.local);
        put(">");
    }
};

std::string block_id(std::string_view channel, std::size_t index) {
    static constexpr char digits[] = "0123456789ABCDEF";
    std::string counter(8, '0');
    for (auto i = counter.size(); i-- > 0; index >>= 4)
        counter[i] = digits[index & 15];
    return "AB_" + std::string(channel.substr(3, 8)) + "_" + counter;
}

// The accumulated state as a standalone audioFormatExtended document. Blocks
// are ordered by rtime and renumbered from one; an initialization block
// becomes a zero-length predecessor of a channel's first block when nothing
// earlier is known.
std::string serialize(const State& state, std::size_t limit, std::span<const std::string> programme_order = {}) {
    Writer w{{}, limit};
    XmlTreeNode afe;
    afe.uri = adm_uri;
    afe.local = "audioFormatExtended";
    auto attributes = state.afe_attributes;
    if (std::none_of(attributes.begin(), attributes.end(), [](const auto& a) { return a.first == "version"; }))
        attributes.emplace_back("version", default_version);
    w.put("<?xml version=\"1.0\" encoding=\"UTF-8\"?>");
    w.start(afe, {}, attributes);
    for (const auto& node : state.others)
        w.element(node, adm_uri);
    for (const auto& id : programme_order)
        if (const auto it = state.elements.find(id); it != state.elements.end())
            w.element(it->second, adm_uri);
    for (const auto& [id, node] : state.elements)
        if (programme_order.empty() || !id.starts_with("APR_"))
            w.element(node, adm_uri);
    for (const auto& [id, channel] : state.channels) {
        XmlTreeNode node = channel.shell;
        std::vector<XmlTreeNode> blocks;
        if (channel.initial && !channel.blocks.empty() && channel.blocks.front().rtime) {
            auto first = *channel.initial;
            set_attribute(first, "rtime", *channel.blocks.front().node.attribute("rtime"));
            set_attribute(first, "duration", "00:00:00.00000");
            blocks.push_back(std::move(first));
        }
        for (const auto& block : channel.blocks)
            blocks.push_back(block.node);
        for (std::size_t i = 0; i < blocks.size(); ++i) {
            set_attribute(blocks[i], "audioBlockFormatID", block_id(id, i + 1));
            node.children.push_back(std::move(blocks[i]));
        }
        w.element(node, adm_uri);
    }
    w.put("</audioFormatExtended>");
    return std::move(w.out);
}

std::string child_text(const XmlTreeNode& node, std::string_view local) {
    for (const auto& child : node.children)
        if (child.uri == adm_uri && child.local == local)
            return std::string(trim(child.text));
    return {};
}

using FileTracks = std::map<std::string, ChnaEntry>;

std::vector<ChnaEntry> chna(const State& state, const XmlTreeNode& root, const FileTracks& file_tracks,
                            const TransportLayout& layout, std::span<const AdmTransportLayout> transports) {
    std::vector<ChnaEntry> rows;
    if (!state.transport) {
        // A file can carry assets for other intervals. Merging the complete
        // CHNA would also recreate UIDs that expired in an earlier update.
        for (auto it = state.elements.lower_bound("ATU_");
             it != state.elements.end() && it->first.starts_with("ATU_"); ++it)
            if (const auto match = file_tracks.find(it->first); match != file_tracks.end())
                rows.push_back(match->second);
        return rows;
    }
    for (const auto& [track, uid, expired] : state.transport->tracks) {
        if (expired)
            continue;
        const auto found = state.elements.find(uid);
        if (found == state.elements.end())
            throw XmlError(XmlErrorKind::invalid, root.where,
                           "transport references " + uid + " without an audioTrackUID");
        const auto match = file_tracks.find(uid);
        const auto has_chna = transports.empty() ? !file_tracks.empty() : transports[layout.owner(track)].has_chna;
        if (has_chna || match != file_tracks.end()) {
            if (match == file_tracks.end())
                fail(AdmErrorKind::invalid_data, AdmStage::binding, "transport UID missing from CHNA: " + uid);
            if (match->second.track_index != track)
                fail(AdmErrorKind::invalid_data, AdmStage::binding, "transport track conflicts with CHNA: " + uid,
                     {.chna_row = match->second.row});
            // parse_document merges and checks the track and pack references.
            rows.push_back(match->second);
            continue;
        }
        ChnaEntry row;
        row.track_index = track;
        row.uid = uid;
        // Keep synthetic entries distinct from an actual row of another file.
        row.row = transports.empty() ? static_cast<std::uint32_t>(rows.size()) : UINT32_MAX;
        row.track_ref = child_text(found->second, "audioTrackFormatIDRef");
        if (row.track_ref.empty()) {
            row.track_ref = child_text(found->second, "audioChannelFormatIDRef");
            row.track_ref = row.track_ref.empty() ? std::string(unassigned_track_format) : row.track_ref + "_00";
        }
        row.pack_ref = child_text(found->second, "audioPackFormatIDRef");
        rows.push_back(std::move(row));
    }
    return rows;
}

// Programme time of the selected (or first) audioProgramme's start.
ExactSeconds programme_origin(const State& state, const std::optional<std::string>& programme,
                              const XmlLimits& limits) {
    const XmlTreeNode* node{};
    if (programme) {
        const auto found = state.elements.find(key(*programme));
        node = found == state.elements.end() ? nullptr : &found->second;
    } else {
        const auto found = state.elements.lower_bound("APR_");
        if (found != state.elements.end() && found->first.starts_with("APR_"))
            node = &found->second;
    }
    if (!node)
        return {};
    return node_time(*node, "start", state.version(), limits).value_or(ExactSeconds{});
}

// The same channel can be used on several object clocks. A later start on
// an unrelated object cannot extend this channel's history window.
using Clocks = std::map<std::string, std::set<ExactSeconds>>;

Clocks channel_clocks(const BoundPresentation& presentation) {
    Clocks result;
    for (const auto& [id, origins] : presentation.matrix_encoder_clocks)
        result.emplace(key(id), origins);
    for (const auto& item : presentation.items) {
        result[key(presentation.channels[item.channel_index].id)].insert(item.start);
        if (item.matrix_channel_id) result[key(*item.matrix_channel_id)].insert(item.start);
    }
    return result;
}

// Places blocks timed from their frame (timeReference local) on the clock of
// the object that uses their channel: rtime = frame time - programme start -
// object start. Each block keeps its frame time, so recomputing after a later
// frame or a rebinding never applies an offset twice. A channel with frame
// times on objects with different starts would need one rtime per object.
bool localise(State& state, const ExactSeconds& programme_start, const Clocks& clocks) {
    bool changed = false;
    for (auto& [id, channel] : state.channels) {
        const auto usage = clocks.find(id);
        ExactSeconds object_start;
        if (usage != clocks.end()) {
            if (usage->second.size() > 1)
                for (const auto& block : channel.blocks)
                    if (block.frame_time)
                        fail(AdmErrorKind::unsupported, AdmStage::timeline,
                             "frame-relative blocks of " + id + " are used by objects with different starts",
                             block.node.where);
            object_start = *usage->second.begin();
        }
        for (auto& block : channel.blocks) {
            if (!block.frame_time)
                continue;
            const auto rtime = *block.frame_time - programme_start - object_start;
            if (rtime < ExactSeconds{})
                fail(AdmErrorKind::invalid_data, AdmStage::timeline, "block starts before its object",
                     block.node.where);
            auto text = adm_time(rtime, state.version(), block.node);
            if (const auto* old = block.node.attribute("rtime"); !old || *old != text) {
                set_attribute(block.node, "rtime", std::move(text));
                changed = true;
            }
            block.rtime = rtime;
        }
    }
    return changed;
}

// Drop finished blocks, keeping the last one as a possible ramp predecessor.
// At an exact end the block to its left can no longer affect the next frame.
bool prune(State& state, const Clocks& clocks, const ExactSeconds& position, const XmlLimits& limits) {
    bool changed = false;
    for (auto& [id, channel] : state.channels) {
        auto& blocks = channel.blocks;
        if (blocks.empty() || !blocks.front().rtime)
            continue;
        const auto usage = clocks.find(id);
        channel.started = usage != clocks.end() && *blocks.front().rtime + *usage->second.begin() < position;
        auto threshold = position;
        if (usage != clocks.end())
            threshold -= *usage->second.rbegin();
        if (id.starts_with("AC_0004")) {
            // HOA gains switch at block boundaries. Drop a finished interval
            // once all users have passed it. Keep overlaps for validation.
            auto first = blocks.begin();
            while (std::next(first) != blocks.end()) {
                const auto duration = node_time(first->node, "duration", state.version(), limits);
                if (!duration || *first->rtime + *duration > std::min(threshold, *std::next(first)->rtime))
                    break;
                ++first;
            }
            if (first != blocks.begin()) {
                blocks.erase(blocks.begin(), first);
                changed = true;
            }
            continue;
        }
        const auto next = std::upper_bound(blocks.begin(), blocks.end(), threshold,
                                           [](const ExactSeconds& t, const Block& b) { return t < *b.rtime; });
        if (next == blocks.begin())
            continue;
        auto first = std::prev(next);
        if (first == blocks.begin() && !channel.initial)
            continue;
        const auto duration = node_time(first->node, "duration", state.version(), limits);
        if (!duration || *first->rtime + *duration > threshold) {
            if (first == blocks.begin())
                continue;
            --first;
        }
        if (first != blocks.begin() || channel.initial) {
            blocks.erase(blocks.begin(), first);
            channel.initial.reset();
            changed = true;
        }
    }
    return changed;
}

// A full snapshot owns its interval and all lookahead. Carry only the
// immediate predecessor of its first block, on the same object clocks.
bool carry_predecessors(State& state, const State& previous, const Clocks& clocks, const Clocks& old_clocks,
                        const ExactSeconds& position, const XmlLimits& limits) {
    bool changed = false;
    for (auto& [id, channel] : state.channels) {
        // HOA gains have no ramp predecessor. The full snapshot replaces
        // earlier lookahead, even if a previous block covered this frame.
        if (id.starts_with("AC_0004"))
            continue;
        const auto usage = clocks.find(id);
        const auto prior = old_clocks.find(id);
        const auto known = previous.channels.find(id);
        if (usage == clocks.end() || prior == old_clocks.end() || usage->second != prior->second ||
            known == previous.channels.end() || channel.blocks.empty())
            continue;
        const auto& old = known->second;
        const auto& first = channel.blocks.front();
        if (!first.rtime || old.blocks.empty() || !old.blocks.front().rtime ||
            *first.rtime + *usage->second.begin() > position)
            continue;
        if (first.key == old.blocks.front().key && first.rtime == old.blocks.front().rtime) {
            if (old.started && (channel.initial || old.initial)) {
                channel.initial = old.initial;
                changed = true;
            }
            continue;
        }
        auto before = std::lower_bound(old.blocks.begin(), old.blocks.end(), *first.rtime,
                                       [](const Block& b, const ExactSeconds& t) { return *b.rtime < t; });
        if (before == old.blocks.begin())
            continue;
        --before;
        const auto duration = node_time(before->node, "duration", previous.version(), limits);
        if (!duration || *before->rtime + *duration < *first.rtime ||
            std::any_of(channel.blocks.begin(), channel.blocks.end(),
                        [&](const Block& b) { return b.key == before->key; }))
            continue;
        if (*before->rtime + *duration > *first.rtime)
            fail(AdmErrorKind::invalid_data, AdmStage::timeline, "authored block overlaps its predecessor",
                 first.node.where);
        // Carry the endpoint alone. Replaying the old interval would make
        // it audible on a second object using the same channel at a delay.
        channel.initial = before->node;
        std::erase_if(channel.initial->children, [](const XmlTreeNode& child) {
            return child.uri == adm_uri && child.local == "jumpPosition";
        });
        changed = true;
    }
    return changed;
}

std::int64_t whole_samples(const ExactSeconds& seconds, std::uint32_t rate, const XmlTreeNode& node,
                           const char* what) {
    const auto samples = seconds * ExactSeconds(rate);
    if (samples.denominator() != 1)
        invalid(node, std::string("frame ") + what + " is not on a sample boundary");
    if (samples.numerator() < 0 || samples.numerator() > std::numeric_limits<std::int64_t>::max())
        invalid(node, std::string("frame ") + what + " outside the sample timeline");
    return samples.numerator().convert_to<std::int64_t>();
}

std::uint32_t frame_capacity(std::uint32_t channels, const AdmReaderLimits& limits, std::size_t signals = 0) {
    const std::size_t per_frame = 2 * std::max(std::size_t{channels} + 1, signals) * sizeof(float);
    const auto capacity = limits.max_pcm_bytes_per_read / per_frame;
    if (capacity == 0)
        fail(AdmErrorKind::resource_limit, AdmStage::reader, "ADM PCM payload limit cannot hold one frame");
    return static_cast<std::uint32_t>(std::min<std::size_t>(capacity, std::numeric_limits<std::uint32_t>::max()));
}

} // namespace

bool adm_detail::same_serial_flow(const std::optional<std::string>& a, const std::optional<std::string>& b) noexcept {
    if (a == b) return true;
    if (!a || !b || a->size() != 36 || b->size() != 36) return false;
    boost::uuids::uuid left, right;
    return boost::uuids::from_chars(a->data(), a->data() + a->size(), left) &&
           boost::uuids::from_chars(b->data(), b->data() + b->size(), right) && left == right;
}

SerialFrameIdentity adm_detail::read_serial_header(std::string_view text, const XmlLimits& limits) {
    auto root = read_xml_tree(text, limits);
    auto frame = read_frame(root, limits);
    return {std::move(frame.header), std::move(frame.start), std::move(frame.duration)};
}

struct AdmSerialReader::Impl {
    AdmSerialOptions options;
    TransportLayout layout;
    XmlLimits xml_limits;
    // File readers plan PCM in AdmReader. A catalogue can use the same
    // metadata state machine without reserving even one sample of PCM.
    std::optional<std::uint32_t> max_frames;
    std::optional<PcmFormat> file_format;
    // A discontinuity seals the old clock. Accept PCM for its successor
    // only after the host has consumed the tail.
    std::unique_ptr<SerialBuffer> buffer, draining;
    bool finished{};
    std::uint64_t xml_origin{};
    SerialDelivery::Replay replay = SerialDelivery::Replay::keep;
    bool can_prime{};
    FileTracks file_tracks;
    std::vector<std::string> complementary;

    // Continuous metadata, present while locked.
    std::optional<State> state;
    std::shared_ptr<const ParsedDocument> document;
    std::optional<CompiledTimeline> timeline;
    std::shared_ptr<const AdmMetadata> metadata;
    SignalBindings bindings;
    MatrixHistory delay_history;
    SerialEncoders encoders;
    LiveHoaIds live_hoa;

    // The previous frame, for continuity.
    std::optional<std::uint64_t> counter;
    std::optional<std::string> flow;
    AdmSerialTimeReference reference{};
    ExactSeconds end;
    ExactSeconds origin; // The previous frame's programme start.
    bool pushed{}; // A frame has been attempted, or the host requested a reset.
    std::uint64_t epoch;

    // The current frame's PCM.
    std::int64_t start_sample{};
    std::uint32_t sample_count{}, consumed{};
    bool waiting{};

    // Divided frames (BS.2125-1 A1.2.4, A1.3.3). Each static chunk index
    // keeps its latest content across the frames of a flow; a frame's last
    // chunk joins them with its own dynamic elements into one snapshot.
    struct Part {
        std::vector<std::pair<std::string, std::string>> attributes; // Of audioFormatExtended.
        std::vector<XmlTreeNode> elements; // In the ADM namespace.
        std::size_t bytes{};               // Of the chunk document.
        std::uint64_t counter{};
        std::optional<std::uint64_t> count_to_same_chunk;
    };
    std::map<std::uint32_t, Part> parts;
    std::size_t part_bytes{};
    // Metadata inherited from a non-divided frame until a chunk claims it.
    std::set<std::string> inherited_ids;
    std::set<std::pair<std::string, std::string>> inherited_others;
    std::optional<Transport> part_transport; // The latest selected transport.
    bool transport_lost{}; // A skipped chunk could have changed the assignment.
    std::uint32_t chunk_count{};                      // numMetadataChunks of the flow.
    // The divided frame being received.
    struct Pending {
        std::uint64_t counter;
        std::optional<std::string> flow;
        ExactSeconds start, duration;
        AdmSerialTimeReference reference;
        std::uint32_t last;
        bool contiguous; // With the previous frame.
        std::vector<XmlTreeNode> declarations;
        std::uint64_t declaration_origin{};
    };
    std::optional<Pending> pending;

    void forget_chunks() noexcept {
        parts.clear();
        part_bytes = 0;
        inherited_ids.clear();
        inherited_others.clear();
        part_transport.reset();
        transport_lost = false;
        chunk_count = 0;
        pending.reset();
    }

    explicit Impl(AdmSerialOptions o)
        : options(std::move(o)), layout(options),
          xml_limits{options.limits.max_axml_bytes, options.limits.max_xml_depth, options.limits.max_xml_nodes,
                     options.limits.max_graph_depth, options.limits.max_expanded_paths,
                     options.limits.max_time_digits, options.limits.max_xml_expanded_name_bytes},
          epoch(options.epoch) {}

    void unlock() noexcept {
        state.reset();
        document.reset();
        timeline.reset();
        metadata.reset();
        bindings.clear();
        delay_history.clear();
        encoders = {};
        live_hoa.packs.clear();
    }

    // Accumulated XML positions refer to the serialised snapshot. Only
    // actual CHNA indices identify locations in the source file.
    XmlLocation source_location(const XmlLocation& where) const {
        return {.chna_row = file_tracks.empty() || where.chna_row == UINT32_MAX ? std::nullopt : where.chna_row};
    }

    ParsedDocument parse_snapshot(const State& snapshot, std::span<const ChnaEntry> rows,
                                  std::span<const std::string> programme_order = {}) const {
        auto axml = serialize(snapshot, options.limits.max_axml_bytes, programme_order);
        try {
            return parse_document(std::move(axml), rows, xml_limits);
        } catch (const XmlError& error) {
            fail(public_kind(error.kind), AdmStage::xml,
                 std::string("accumulated S-ADM metadata: ") + error.what(), source_location(error.where));
        }
    }

    void compile(bool rebuild, bool full, bool same_clock, const State* previous, const ExactSeconds& programme_start,
                 std::uint64_t start, std::uint32_t count, const XmlTreeNode& root) {
        const auto& limits = options.limits;
        const auto pcm = file_format.value_or(PcmFormat{options.sample_rate, options.channels, 32, start + count, true});
        const auto rows = rebuild ? chna(*state, root, file_tracks, layout, options.transports) : std::vector<ChnaEntry>{};
        SerialEncoders current;
        const auto bind = [&](bool parse) {
            current = {};
            if (parse)
                document = std::make_shared<const ParsedDocument>(parse_snapshot(*state, rows));
            try {
                return compile_presentation(document, pcm, options.programme_id,
                                            {limits.max_binding_work, limits.max_time_digits}, complementary,
                                            &current, options.matrix_variables, options.matrix_fir,
                                            options.object_controls);
            } catch (const BindingError& error) {
                if (error.kind == BindingErrorKind::missing_track && (file_format || !options.transports.empty()) && state->transport &&
                    state->transport->multiple_interfaces)
                    fail(AdmErrorKind::unmapped_track, AdmStage::binding,
                         error.path + ": UID has no track on the selected transport inputs");
                fail(public_kind(error.kind), AdmStage::binding, error.what(), source_location(error.where));
            }
        };
        // Bind on the programme clock first. The same channel ID can have
        // different owners or start times in this snapshot.
        if (rebuild)
            localise(*state, programme_start, {});
        auto presentation = bind(rebuild);
        auto clocks = channel_clocks(presentation);
        if (rebuild && localise(*state, programme_start, clocks)) {
            presentation = bind(true);
            clocks = channel_clocks(presentation);
        }
        replay = SerialDelivery::Replay::keep;
        if (rebuild) {
            const ExactSeconds position(start, options.sample_rate);
            const auto no_initial = [](const State& s) {
                return std::ranges::none_of(s.channels, [](const auto& pair) { return pair.second.initial.has_value(); });
            };
            const bool self_contained = file_format && full && no_initial(*state);
            // Resolve actual channel users with the same binding as file ADM.
            // If history changes the document, bind the retained snapshot.
            const bool changed = previous &&
                carry_predecessors(*state, *previous, clocks, channel_clocks(timeline->presentation()),
                                    position, xml_limits);
            if (file_format && full) {
                // History can only change channel.initial. A prior full frame
                // without authored initialisers can prime this one once every
                // carried initialiser has expired. An intervening metadata
                // update or divided frame breaks that guarantee.
                if (!changed) replay = SerialDelivery::Replay::here;
                else if (can_prime && no_initial(*previous)) replay = SerialDelivery::Replay::previous_full;
            }
            can_prime = self_contained;
            if (prune(*state, clocks, position, xml_limits) || changed)
                presentation = bind(true);
        }
        // Live sources follow UIDs across track changes. File replay needs
        // a fixed track map so that priming observes the same physical PCM.
        if (rebuild) {
            if (same_clock && (encoders.rows != current.rows || (file_format && encoders.tracks != current.tracks)))
                fail(AdmErrorKind::unsupported, AdmStage::binding, "changing S-ADM matrix encoder", root.where);
            encoders = std::move(current);
        }
        try {
            timeline = compile_timeline(std::move(presentation),
                                        {limits.max_compiled_blocks, limits.max_compiled_items,
                                         limits.max_endpoint_checks, limits.max_frame_metadata_bytes},
                                        file_format ? nullptr : &live_hoa,
                                        {static_cast<std::int64_t>(start), static_cast<std::int64_t>(start + count)});
        } catch (const BindingError& error) {
            fail(public_kind(error.kind), AdmStage::timeline, error.what(), source_location(error.where));
        }
        // The timeline and its metadata now own this interval. Keep only
        // what a following update can still reach before merging its blocks.
        prune(*state, clocks, ExactSeconds(start + count, options.sample_rate), xml_limits);
        auto snapshot = make_metadata(*timeline, !file_tracks.empty() || (!file_format && options.transports.empty()));
        snapshot->xml_carrier = AdmXmlCarrier::serial;
        if (state->transport) snapshot->transport_id = state->transport->id;
        if (!options.transports.empty()) {
            const auto locate = [&](auto& source) {
                if (!source.physical_track) return;
                const auto track = *source.physical_track;
                const auto slot = layout.owner(track);
                source.transport_id = options.transports[slot].id;
                source.transport_track = track - layout.offsets[slot];
                if (source.chna_row == UINT32_MAX) source.chna_row.reset();
            };
            for (auto& element : snapshot->elements) {
                locate(element);
                for (auto& term : element.matrix_terms) locate(term);
                for (auto& bus : element.matrix_buses)
                    for (auto& term : bus.matrix_terms) locate(term);
            }
        }
        metadata = std::move(snapshot);
        bindings = index_bindings(*metadata);
        if (!file_format) {
            max_frames = frame_capacity(options.channels, options.limits, bindings.size());
            if (options.matrix_fir) return;
            DelayPlan delays;
            include_delays(delays, *metadata);
            delay_history.prepare(delays, options.limits.max_matrix_delay_bytes, true);
            delay_history.check_live(*timeline, start, start + count);
        }
    }

    AdmSerialFrame push(std::string_view text, AdmCatalogue* catalogue = nullptr,
                        std::vector<AdmTransportInfo>* inventory = nullptr) {
        try {
            return apply_frame(text, catalogue, inventory);
        } catch (const XmlError& error) {
            fail(public_kind(error.kind), AdmStage::xml, error.what(), error.where);
        }
    }

    void resolve_transport(Frame& frame, std::vector<AdmTransportInfo>* inventory) const {
        const auto& entries = frame.declarations;
        if (entries.empty()) return;
        if (inventory) {
            for (const auto& entry : entries)
                inventory->push_back(describe_transport(entry));
            return;
        }
        if (!options.transports.empty()) {
            Transport joined;
            joined.multiple_interfaces = true;
            std::vector<bool> declared(options.transports.size());
            std::set<std::string> mapped;
            for (const auto& entry : entries) {
                const auto id = trim(required(entry, "transportID"));
                const auto selected = layout.indices.find(key(id));
                if (selected == layout.indices.end()) continue;
                const auto slot = selected->second;
                declared[slot] = true;
                auto local = read_transport(entry, entry.uri, options.transports[slot].channels);
                for (auto& track : local) {
                    if (!mapped.insert(track.uid).second)
                        fail(AdmErrorKind::ambiguous_binding, AdmStage::binding,
                             "audioTrackUID mapped on multiple inputs: " + track.uid, entry.where);
                    track.index += layout.offsets[slot];
                    joined.tracks.push_back(std::move(track));
                }
            }
            for (std::size_t slot = 0; slot < declared.size(); ++slot)
                if (!declared[slot])
                    fail(AdmErrorKind::missing_transport, AdmStage::binding,
                         "missing transport " + options.transports[slot].id, entries.front().where);
            frame.transport = std::move(joined);
            return;
        }
        auto selected = entries.begin();
        if (options.transport_id) {
            const auto id = key(*options.transport_id);
            selected = std::ranges::find_if(entries, [&](const auto& entry) {
                return key(required(entry, "transportID")) == id;
            });
            if (selected == entries.end()) {
                if (file_format)
                    fail(AdmErrorKind::missing_transport, AdmStage::binding,
                         "SXML frame lacks requested transport " + *options.transport_id, entries.front().where);
                invalid(entries.front(), "frame lacks the selected transportTrackFormat");
            }
        } else if (entries.size() != 1) {
            unsupported(entries.front(), "several transportTrackFormat elements need a selected transportID");
        }
        frame.transport = Transport{std::string(trim(required(*selected, "transportID"))),
                                    read_transport(*selected, selected->uri, options.channels), entries.size() > 1};
    }

    AdmSerialFrame apply_frame(std::string_view text, AdmCatalogue* catalogue,
                               std::vector<AdmTransportInfo>* inventory) {
        auto root = read_xml_tree(text, xml_limits);
        auto frame = read_frame(root, xml_limits);
        // A divided frame can inherit an earlier chunk's mapping. Report
        // declarations on the chunk that actually carried them.
        frame.header.transport_tracks = !frame.declarations.empty();
        const auto& header = frame.header;
        const bool same_flow = counter && same_serial_flow(flow, header.flow_id);
        const bool pending_flow = pending && same_serial_flow(pending->flow, header.flow_id);
        if ((same_flow && reference != header.time_reference) ||
            (pending_flow && pending->reference != header.time_reference))
            invalid(root, "timeReference changes within a flow");
        // Dropping a pending frame breaks continuity even if the next
        // counter and start happen to follow the last completed frame.
        const bool same_frame = pending_flow && pending->counter == header.counter;
        if (file_format && pending && !same_frame)
            fail(AdmErrorKind::invalid_data, AdmStage::timeline, "incomplete divided frame in SXML", root.where);
        frame.contiguous = same_frame ? pending->contiguous :
            !pending && same_flow && *counter + 1 == header.counter && end == frame.start;
        if (header.type == AdmSerialFrameType::divided) {
            if (same_flow && *counter == header.counter)
                invalid(root, "divided frame chunk after the frame's last chunk");
            if (!same_frame && !frame.contiguous)
                forget_chunks();
            begin_chunk(root, frame);
            // Files and grouped inputs resolve the last declaration set in
            // the divided frame. Discovery and binding use the same set.
            if ((file_format || !options.transports.empty()) && *header.chunk != header.chunk_count) {
                if (!frame.declarations.empty()) {
                    pending->declarations = std::move(frame.declarations);
                    pending->declaration_origin = xml_origin;
                }
            } else {
                const auto current_origin = xml_origin;
                if (frame.declarations.empty() && !pending->declarations.empty()) {
                    frame.declarations = std::move(pending->declarations);
                    xml_origin = pending->declaration_origin;
                }
                resolve_transport(frame, inventory);
                xml_origin = current_origin;
            }
            if (inventory) {
                const auto status = *header.chunk == header.chunk_count ? AdmSerialStatus::presented
                                                                        : AdmSerialStatus::partial;
                return {header, status, epoch};
            }
            return apply_chunk(root, frame, text.size(), catalogue);
        }
        if (same_frame)
            invalid(root, "a divided frame cannot end with another frame type");
        resolve_transport(frame, inventory);
        if (inventory) {
            if (header.type == AdmSerialFrameType::intermediate)
                fail(AdmErrorKind::invalid_data, AdmStage::timeline, "incomplete initial SXML frame", root.where);
            return {header, AdmSerialStatus::presented, epoch};
        }
        // Another frame type ends the flow's chunk sequence.
        forget_chunks();
        return present(root, frame, frame.header.type != AdmSerialFrameType::intermediate, catalogue);
    }

    // A chunk of a divided frame. Chunks of one frame share its counter,
    // flow, times and numMetadataChunks and arrive in index order; the last
    // index holds the dynamic metadata and ends the frame.
    void begin_chunk(const XmlTreeNode& root, Frame& frame) {
        const auto& header = frame.header;
        if (chunk_count && chunk_count != header.chunk_count)
            invalid(root, "numMetadataChunks changes within a flow");
        if (pending) {
            if (pending->start != frame.start || pending->duration != frame.duration)
                invalid(root, "chunks of one divided frame disagree on its times");
            if (*header.chunk <= pending->last)
                invalid(root, "divided frame chunk repeated or out of order");
        } else {
            if (!chunk_count && frame.contiguous && state) {
                for (const auto& [id, element] : state->elements)
                    inherited_ids.insert(id);
                for (const auto& element : state->others)
                    inherited_others.emplace(element.uri, element.local);
            }
            chunk_count = header.chunk_count;
            pending = Pending{header.counter, header.flow_id, frame.start, frame.duration,
                              header.time_reference, 0, frame.contiguous, {}};
        }
        if (file_format && !state && *header.chunk != pending->last + 1)
            fail(AdmErrorKind::invalid_data, AdmStage::timeline, "incomplete initial divided frame in SXML", root.where);
        // Chunk indices increase within a frame. Once we pass a scheduled
        // index (BS.2125-1 Table 11), its previous contents are stale.
        auto it = parts.upper_bound(pending->last);
        while (it != parts.end() && it->first < *header.chunk) {
            const auto& part = it->second;
            if (part.count_to_same_chunk != header.counter - part.counter) {
                ++it;
                continue;
            }
            if (file_format)
                fail(AdmErrorKind::invalid_data, AdmStage::timeline,
                     "missing scheduled SXML chunk " + std::to_string(it->first), root.where);
            part_bytes -= part.bytes;
            it = parts.erase(it);
            pending->contiguous = frame.contiguous = false;
            inherited_ids.clear();
            inherited_others.clear();
            // The first mapping after the loss supersedes any declaration
            // before it, including declarations earlier in this frame.
            pending->declarations.clear();
            part_transport.reset();
            transport_lost = true;
        }
        pending->last = *header.chunk;
    }

    AdmSerialFrame apply_chunk(const XmlTreeNode& root, Frame& frame, std::size_t bytes, AdmCatalogue* catalogue) {
        const auto& header = frame.header;
        Part part;
        if (frame.afe) {
            XmlTreeNode afe = *frame.afe;
            canonical_namespace(afe, frame.afe->uri);
            part.attributes = std::move(afe.attributes);
            part.elements = std::move(afe.children);
        }
        if (frame.transport) {
            part_transport = frame.transport;
            transport_lost = false;
        }
        // Identifiers, blocks and transport are checked in isolation, as for
        // a waiting frame.
        State isolated;
        apply(isolated, frame, xml_limits);

        if (*header.chunk != chunk_count) {
            // A local block time counts from its own frame, so it cannot be
            // kept for later frames.
            if (frame.local)
                for (const auto& element : part.elements)
                    for (const auto& block : element.children)
                        if (block.local == "audioBlockFormat" &&
                            (block.attribute("lstart") || block.attribute("lduration")))
                            unsupported(block, "a static chunk of a local flow carries frame-relative blocks");
            part.bytes = bytes;
            part.counter = header.counter;
            part.count_to_same_chunk = header.count_to_same_chunk;
            const auto old = parts.find(*header.chunk);
            const auto kept = part_bytes - (old == parts.end() ? 0 : old->second.bytes);
            if (bytes > options.limits.max_axml_bytes - kept)
                throw XmlError(XmlErrorKind::resource_limit, root.where,
                               "kept S-ADM chunks exceed the AXML byte budget");
            part_bytes = kept + bytes;
            parts.insert_or_assign(*header.chunk, std::move(part));
            AdmSerialFrame result{header, AdmSerialStatus::partial, epoch};
            sample_count = consumed = 0;
            return result;
        }

        // Continuous metadata can stand in for unseen static chunks.
        // A missed update requires the missing parts and a fresh mapping.
        pending.reset();
        const bool all = parts.size() == chunk_count - 1;
        if (transport_lost || (!all && !(state && frame.contiguous))) {
            frame.transport.reset();
            frame.afe = nullptr;
            return present(root, frame, false, catalogue);
        }
        XmlTreeNode shell;
        shell.uri = adm_uri;
        shell.local = "audioFormatExtended";
        shell.where = frame.afe ? frame.afe->where : root.where;
        XmlTreeNode combined = shell;
        const auto add = [&](const Part& source) {
            if (!source.attributes.empty())
                combined.attributes = source.attributes;
            combined.children.insert(combined.children.end(), source.elements.begin(), source.elements.end());
        };
        for (const auto& [index, kept] : parts)
            add(kept);
        add(part);
        if (all) {
            inherited_ids.clear();
            inherited_others.clear();
        } else {
            // A later replacement can withdraw an ID. Once it has appeared
            // in a chunk, never restore it from the preceding snapshot.
            for (const auto& element : combined.children) {
                const auto* attribute = element.uri == adm_uri ? id_attribute(element.local) : nullptr;
                if (attribute)
                    inherited_ids.erase(key(canonical_adm_id(element.local, required(element, attribute), element.where)));
                else
                    inherited_others.erase({element.uri, element.local});
            }
            // Channel formats are dynamic: they come from the chunks alone.
            if (combined.attributes.empty())
                combined.attributes = state->afe_attributes;
            for (const auto& [id, element] : state->elements)
                if (inherited_ids.contains(id))
                    combined.children.push_back(element);
            for (const auto& element : state->others)
                if (inherited_others.contains({element.uri, element.local}))
                    combined.children.push_back(element);
        }
        // Inheritance from a non-divided frame ends when all static
        // chunks have arrived. Keep only actual divided-frame assignments.
        frame.transport = !all && !part_transport ? state->transport : part_transport;
        frame.afe = &shell;
        frame.combined = std::move(combined);
        return present(root, frame, true, catalogue);
    }

    AdmSerialFrame present(const XmlTreeNode& root, Frame& frame, bool complete, AdmCatalogue* catalogue) {
        const auto& header = frame.header;
        const bool same_flow = counter && same_serial_flow(flow, header.flow_id);
        const bool continuous = state && frame.contiguous;
        if (!options.transports.empty() && complete && !frame.transport)
            fail(AdmErrorKind::missing_transport, AdmStage::binding,
                 "multi-input frame lacks transport declarations", root.where);
        if (file_format && options.transport_id && complete && !frame.transport)
            fail(AdmErrorKind::missing_transport, AdmStage::binding,
                 "SXML frame lacks requested transport " + *options.transport_id, root.where);
        if (complete && !frame.transport && file_tracks.empty())
            invalid(root, "a complete frame lacks a transportTrackFormat");
        if (catalogue) {
            if (!complete)
                fail(AdmErrorKind::invalid_data, AdmStage::timeline, "incomplete initial SXML frame", root.where);
            State initial;
            std::vector<std::string> order;
            apply(initial, frame, xml_limits, &order);
            // The first frame supplies the origin, independent of which
            // programme a host might subsequently select.
            localise(initial, frame.start, {});
            const auto parsed = parse_snapshot(initial, chna(initial, root, file_tracks, layout, options.transports), order);
            *catalogue = {file_format->sample_rate, file_format->channels, file_format->bits_per_sample,
                          file_format->frame_count, programme_infos(parsed), default_programme_id(parsed),
                          initial.transport ? initial.transport->id : std::nullopt};
            return {header, AdmSerialStatus::presented, epoch};
        }
        const bool rebuild = complete || frame.afe || frame.transport || !header.changes.empty();
        std::optional<State> previous;
        if (complete) {
            if (continuous)
                previous = std::move(state);
            state.emplace();
        } else if (!continuous) {
            unlock();
        }
        if (rebuild) {
            // Validate the identifiers in an isolated update while waiting.
            // References to absent definitions can only be bound after sync.
            State isolated;
            apply(state ? *state : isolated, frame, xml_limits);
        }

        // A gap in the same flow retains its clock while waiting. A reset,
        // failed push or flow change leaves no programme start to subtract.
        const auto programme_start = state ? programme_origin(*state, options.programme_id, xml_limits)
                                           : (same_flow ? origin : ExactSeconds{});
        const auto start = whole_samples(frame.start - programme_start, options.sample_rate, root, "start");
        const auto samples = whole_samples(frame.duration, options.sample_rate, root, "duration");
        if (samples > std::numeric_limits<std::uint32_t>::max() ||
            start > std::numeric_limits<std::int64_t>::max() - samples)
            unsupported(root, "frame duration exceeds the sample timeline or one read");
        const auto count = static_cast<std::uint32_t>(samples);

        const bool same_clock = continuous && programme_start == origin;
        AdmSerialFrame result{header, {}, {}};
        result.header.start_sample = start;
        result.header.sample_count = count;
        if (state) {
            const auto* history = previous && programme_start == origin ? &*previous : nullptr;
            if (!same_clock) delay_history.clear();
            const bool full = complete && header.type != AdmSerialFrameType::divided;
            compile(rebuild, full, same_clock, history, programme_start, static_cast<std::uint64_t>(start), count, root);
            result.status = continuous || !pushed ? AdmSerialStatus::presented : AdmSerialStatus::resynchronised;
            waiting = false;
        } else {
            result.status = AdmSerialStatus::waiting;
            waiting = true;
        }
        // The scenes of a frame that does not continue the previous one, or
        // that moves the sample clock to another programme start, start a
        // new epoch.
        result.epoch = epoch + (pushed && (!frame.contiguous || programme_start != origin));
        if (options.matrix_fir && !file_format) {
            if (!same_clock || waiting) seal();
            if (!buffer) buffer = std::make_unique<SerialBuffer>(result.epoch, start);
            buffer->append(options, timeline, metadata, std::move(bindings), count, *max_frames);
        }
        origin = programme_start;
        pushed = true;
        counter = header.counter;
        flow = header.flow_id;
        reference = header.time_reference;
        end = frame.start + frame.duration;
        start_sample = start;
        sample_count = count;
        consumed = 0;
        epoch = result.epoch;
        return result;
    }

    void seal() noexcept {
        if (buffer && !buffer->empty()) draining = std::move(buffer);
        else buffer.reset();
    }

    struct Sources {
        PcmBlock single;
        std::vector<PcmBlock> named;
        std::span<const PcmBlock> blocks() const {
            return named.empty() ? std::span(&single, 1) : std::span<const PcmBlock>(named);
        }
    };

    // Validate every interface against the input clock before touching
    // either the synchronous history or the buffered windows.
    Sources source_blocks(const float* interleaved, std::uint32_t& frames,
                          std::span<const AdmTransportPcm> inputs) {
        if (frames == 0 || (!interleaved && inputs.empty()))
            fail(AdmErrorKind::invalid_argument, AdmStage::reader, "S-ADM read requires PCM and positive capacity");
        const auto position = start_sample + consumed;
        Sources result{{interleaved, options.channels, 0}, {}};
        if (!inputs.empty()) {
            auto& sources = result.named;
            if (inputs.size() != options.transports.size())
                fail(AdmErrorKind::invalid_argument, AdmStage::reader, "one PCM block is required per transport");
            sources.resize(inputs.size());
            for (const auto& block : inputs) {
                const auto it = layout.indices.find(key(block.transport_id));
                if (it == layout.indices.end() || sources[it->second].samples)
                    fail(AdmErrorKind::invalid_argument, AdmStage::reader, "unknown or repeated PCM transport");
                if (!block.interleaved || !block.frame_count || block.channels != options.transports[it->second].channels)
                    fail(AdmErrorKind::invalid_argument, AdmStage::reader, "PCM block has no samples or the wrong width");
                if (block.start_sample != position || block.epoch != epoch || block.sample_rate != options.sample_rate)
                    fail(AdmErrorKind::invalid_argument, AdmStage::reader, "PCM block is on a different sample clock");
                sources[it->second] = {block.interleaved, block.channels, layout.offsets[it->second]};
                frames = std::min(frames, block.frame_count);
            }
        }
        if (!max_frames) max_frames = frame_capacity(options.channels, options.limits);
        frames = std::min({frames, sample_count - consumed, *max_frames});
        return result;
    }

    std::uint32_t write(const float* interleaved, std::uint32_t frames, std::span<const AdmTransportPcm> inputs) {
        if (consumed == sample_count) return 0;
        const auto pcm = source_blocks(interleaved, frames, inputs);
        if (draining) return 0;
        const auto n = buffer->write(pcm.blocks(), frames);
        consumed += n;
        return n;
    }

    std::shared_ptr<const SceneFrame> read(const float* interleaved, std::uint32_t count,
                                           std::span<const AdmTransportPcm> inputs = {}) {
        if (options.matrix_fir)
            fail(AdmErrorKind::invalid_argument, AdmStage::reader, "buffered S-ADM requires write and pull");
        if (consumed == sample_count) return {};
        const auto position = start_sample + consumed;
        const auto pcm = source_blocks(interleaved, count, inputs);
        SceneFrameData data;
        if (!waiting && timeline) {
            const auto readable = static_cast<std::int64_t>(timeline->presentation().readable_frames);
            if (position < readable) {
                auto plan = [&] {
                    try {
                        return timeline->plan_frame(position, static_cast<std::uint32_t>(
                                                                  std::min<std::int64_t>(count, readable - position)));
                    } catch (const BindingError& error) {
                        fail(public_kind(error.kind), AdmStage::timeline, error.what());
                    }
                }();
                count = plan.sample_count;
                data.elements = std::move(plan.elements);
            }
        }
        data.info = {epoch, options.sample_rate, position, count, {}};
        if (!data.elements.empty()) read_planes(data, bindings, *metadata, pcm.blocks(), delay_history);
        auto result = SceneFrame::create(data);
        if (!result)
            fail(AdmErrorKind::invalid_data, AdmStage::reader,
                 "S-ADM PCM or metadata produced an invalid scene frame (FrameError " +
                     std::to_string(static_cast<unsigned>(result.error)) + ")");
        delay_history.append(pcm.blocks(), count, metadata.get(), position);
        consumed += count;
        return std::move(result.frame);
    }
};

AdmSerialReader::AdmSerialReader(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
AdmSerialReader::~AdmSerialReader() noexcept = default;

std::unique_ptr<AdmSerialReader> AdmSerialReader::create(AdmSerialOptions options) {
    if (options.matrix_fir && !options.matrix_variables) options.matrix_variables.emplace();
    if (!options.matrix_fir && options.matrix_max_delay_samples)
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "a live matrix delay limit requires buffered delivery");
    validate_matrix_variables(options.matrix_variables);
    validate_object_controls(options.object_controls);
    if (options.sample_rate == 0 || (options.channels == 0 && options.transports.empty()))
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "S-ADM reader requires a sample rate and PCM tracks");
    const auto& l = options.limits;
    for (const auto value : {l.max_axml_bytes, l.max_xml_expanded_name_bytes, l.max_xml_nodes, l.max_xml_depth,
                             l.max_graph_depth, l.max_expanded_paths, l.max_time_digits, l.max_binding_work,
                             l.max_compiled_blocks, l.max_compiled_items, l.max_endpoint_checks,
                             l.max_frame_metadata_bytes, l.max_pcm_bytes_per_read, l.max_matrix_delay_bytes})
        if (value == 0)
            fail(AdmErrorKind::invalid_argument, AdmStage::reader, "ADM reader limits must be positive");
    auto impl = std::make_unique<Impl>(std::move(options));
    impl->max_frames = frame_capacity(impl->options.channels, impl->options.limits);
    return std::unique_ptr<AdmSerialReader>(new AdmSerialReader(std::move(impl)));
}

std::unique_ptr<AdmSerialReader> adm_detail::SerialDelivery::for_file(AdmSerialOptions options, PcmFormat format,
                                                                     std::span<const ChnaEntry> chna,
                                                                     std::vector<std::string> complementary,
                                                                     bool matrix_fir) {
    options.sample_rate = format.sample_rate;
    options.channels = format.channels;
    // The file reader has validated the container format and limits.
    auto impl = std::make_unique<AdmSerialReader::Impl>(std::move(options));
    impl->file_format = format;
    impl->options.matrix_fir = matrix_fir;
    impl->complementary = std::move(complementary);
    for (const auto& row : chna)
        if (!impl->file_tracks.emplace(key(row.uid), row).second)
            fail(AdmErrorKind::ambiguous_binding, AdmStage::binding,
                 "duplicate audioTrackUID across CHNA inputs: " + row.uid, {.chna_row = row.row});
    return std::unique_ptr<AdmSerialReader>(new AdmSerialReader(std::move(impl)));
}

std::optional<AdmCatalogue> adm_detail::SerialDelivery::catalogue(AdmSerialReader& reader, std::string_view xml) {
    AdmCatalogue result;
    if (reader.impl_->push(xml, &result).status == AdmSerialStatus::partial)
        return std::nullopt;
    return result;
}

bool adm_detail::SerialDelivery::transports(AdmSerialReader& reader, std::string_view xml,
                                            std::vector<AdmTransportInfo>& result) {
    return reader.impl_->push(xml, nullptr, &result).status != AdmSerialStatus::partial;
}

void AdmSerialReader::set_object_controls(AdmObjectControls controls) {
    adm_detail::validate_object_controls(controls);
    impl_->options.object_controls = std::move(controls);
}

AdmSerialFrame AdmSerialReader::push(std::string_view frame) {
    auto& state = *impl_;
    if (state.finished)
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "reset after finishing S-ADM input");
    if (state.consumed != state.sample_count)
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "S-ADM frame pushed before the previous PCM was read");
    try {
        return state.push(frame);
    } catch (...) {
        state.seal();
        auto tail = std::move(state.draining);
        reset();
        state.draining = std::move(tail);
        throw;
    }
}

std::shared_ptr<const SceneFrame> AdmSerialReader::read(const float* interleaved, std::uint32_t max_frames) {
    if (!impl_->options.transports.empty())
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "named PCM inputs require read_multi");
    return impl_->read(interleaved, max_frames);
}

std::shared_ptr<const SceneFrame> AdmSerialReader::read_multi(std::span<const AdmTransportPcm> inputs,
                                                             std::uint32_t max_frames) {
    if (impl_->options.transports.empty())
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "read_multi requires named PCM inputs");
    return impl_->read(nullptr, max_frames, inputs);
}

bool AdmSerialReader::buffered() const noexcept { return impl_->options.matrix_fir; }
bool AdmSerialReader::finished() const noexcept { return impl_->finished; }

std::uint32_t AdmSerialReader::write(const float* pcm, std::uint32_t frames) {
    if (!buffered() || !impl_->options.transports.empty())
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "write requires buffered single-input S-ADM");
    return impl_->write(pcm, frames, {});
}

std::uint32_t AdmSerialReader::write_multi(std::span<const AdmTransportPcm> inputs, std::uint32_t frames) {
    if (!buffered() || impl_->options.transports.empty())
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "write_multi requires buffered named S-ADM inputs");
    return impl_->write(nullptr, frames, inputs);
}

AdmSerialOutput AdmSerialReader::pull(std::uint32_t frames) {
    if (!buffered() || !frames)
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "pull requires buffered S-ADM and positive capacity");
    auto& state = *impl_;
    auto* next = state.draining ? state.draining.get() : state.buffer.get();
    if (!next) return {};
    try {
        return next->pull(frames, state.options.sample_rate, bool(state.draining), state.delay_history);
    } catch (const BindingError& error) {
        fail(public_kind(error.kind), AdmStage::timeline, error.what(), state.source_location(error.where));
    }
}

void AdmSerialReader::commit_pull() noexcept {
    if (impl_->draining) {
        impl_->draining->commit();
        if (impl_->draining->empty()) impl_->draining.reset();
    } else if (impl_->buffer) impl_->buffer->commit();
}

void AdmSerialReader::finish() {
    if (!buffered() || remaining() || impl_->pending)
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "finish requires complete buffered S-ADM input");
    impl_->seal();
    impl_->finished = true;
}

const adm_detail::CompiledTimeline& adm_detail::SerialDelivery::timeline(const AdmSerialReader& reader) noexcept {
    return *reader.impl_->timeline;
}

std::uint64_t& adm_detail::SerialDelivery::xml_origin(AdmSerialReader& reader) noexcept {
    return reader.impl_->xml_origin;
}

adm_detail::SerialDelivery::Replay adm_detail::SerialDelivery::replay(const AdmSerialReader& reader) noexcept {
    return reader.impl_->replay;
}

void adm_detail::SerialDelivery::skip(AdmSerialReader& reader, std::uint32_t frames) noexcept {
    reader.impl_->consumed += frames;
}

void adm_detail::SerialDelivery::undo(AdmSerialReader& reader, const SceneFrame& frame) noexcept {
    if (!reader.impl_->file_format) reader.impl_->delay_history.undo(frame.data().info.sample_count);
    reader.impl_->consumed -= frame.data().info.sample_count;
}

std::uint32_t AdmSerialReader::remaining() const noexcept { return impl_->sample_count - impl_->consumed; }

void AdmSerialReader::reset() noexcept {
    auto& state = *impl_;
    state.unlock();
    state.forget_chunks();
    state.counter.reset();
    state.buffer.reset();
    state.draining.reset();
    state.finished = false;
    state.pushed = true;
    state.sample_count = state.consumed = 0;
}

std::shared_ptr<const AdmMetadata> AdmSerialReader::metadata() const noexcept { return impl_->metadata; }

} // namespace ooa
