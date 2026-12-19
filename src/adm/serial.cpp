// SPDX-License-Identifier: Apache-2.0
#include "ooa/adm_serial.hpp"

#include "reader_detail.hpp"
#include "xml_arena.hpp"
#include "xml_tree.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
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
// BS.2125 allows the fractional S forms in frame times.
constexpr unsigned frame_time_version = 2;

[[noreturn]] void fail(AdmErrorKind kind, AdmStage stage, std::string message, XmlLocation where = {}) {
    AdmDiagnostic diagnostic{kind, stage, std::move(message), std::nullopt, {}, {}, {}, {}};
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

struct Frame {
    AdmSerialFrameHeader header;
    ExactSeconds start, duration;
    bool local{}; // timeReference local
    std::optional<std::vector<Track>> transport;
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

Frame read_frame(const XmlTreeNode& root, const XmlLimits& limits, const AdmSerialOptions& options) {
    if (root.local != "frame" || (!root.uri.empty() && root.uri != adm_uri))
        unsupported(root, "document is not an S-ADM frame");
    check_attributes(root, {"version"});
    if (const auto* version = root.attribute("version")) {
        const auto v = trim(*version);
        if (v != "ITU-R_BS.2125-0" && v != "ITU-R_BS.2125-1")
            unsupported(root, "unsupported S-ADM version " + std::string(v));
    }
    const auto& uri = root.uri;
    const XmlTreeNode* header{};
    Frame frame;
    for (const auto& child : root.children) {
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
    std::map<std::string, const XmlTreeNode*> transports;
    for (const auto& child : header->children) {
        if (child.uri != uri || child.local == "profileList")
            continue;
        if (child.local == "frameFormat") {
            if (format)
                invalid(child, "multiple frameFormat elements");
            format = &child;
        } else if (child.local == "transportTrackFormat") {
            const auto id = key(required(child, "transportID"));
            if (id.empty() || !transports.emplace(id, &child).second)
                invalid(child, "empty or duplicate transportID");
        } else {
            unsupported(child, "unsupported " + child.local + " in frameHeader");
        }
    }
    if (!transports.empty()) {
        if (!options.transport_id && transports.size() != 1)
            unsupported(*header, "several transportTrackFormat elements need a selected transportID");
        const auto chosen = options.transport_id ? transports.find(key(*options.transport_id)) : transports.begin();
        if (chosen == transports.end())
            invalid(*header, "frame lacks the selected transportTrackFormat");
        frame.transport = read_transport(*chosen->second, uri, options.channels);
        frame.header.transport_tracks = true;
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
    frame.start = parse_source_time(trim(h.start), false, frame_time_version, limits, format->where).seconds;
    const auto duration = trim(h.duration);
    frame.duration = parse_source_time(duration, duration.find(':') == std::string_view::npos,
                                       frame_time_version, limits, format->where)
                         .seconds;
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
    std::vector<Track> transport;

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
    const auto value = parse_source_time(text, text.find(':') == std::string_view::npos, frame_time_version,
                                         limits, node.where)
                           .seconds;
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
            if (child.attribute("lstart") || child.attribute("lduration"))
                invalid(child, "lstart and lduration require timeReference local");
            auto start = node_time(child, "rtime", state.version(), limits);
            channel.blocks.push_back({std::move(id), std::move(start), std::move(child), std::nullopt});
            continue;
        }
        if (child.attribute("rtime") || child.attribute("duration"))
            invalid(child, "timeReference local uses lstart and lduration in place of rtime and duration");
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

void apply(State& state, Frame& frame, const XmlLimits& limits) {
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
    for (const auto& track : state.transport)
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
    for (auto& track : state.transport)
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
std::string serialize(const State& state, std::size_t limit) {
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
    for (const auto& [id, node] : state.elements)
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

std::vector<ChnaEntry> chna(const State& state, const XmlTreeNode& root) {
    std::vector<ChnaEntry> rows;
    for (const auto& [track, uid, expired] : state.transport) {
        if (expired)
            continue;
        const auto found = state.elements.find(uid);
        if (found == state.elements.end())
            throw XmlError(XmlErrorKind::invalid, root.where,
                           "transport references " + uid + " without an audioTrackUID");
        ChnaEntry row;
        row.track_index = track;
        row.uid = uid;
        row.row = static_cast<std::uint32_t>(rows.size());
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
    for (const auto& item : presentation.items)
        result[key(presentation.channels[item.channel_index].id)].insert(item.start);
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

std::uint32_t frame_capacity(std::uint32_t channels, const AdmReaderLimits& limits) {
    const std::size_t per_frame = 2 * (std::size_t{channels} + 1) * sizeof(float);
    const auto capacity = limits.max_pcm_bytes_per_read / per_frame;
    if (capacity == 0)
        fail(AdmErrorKind::resource_limit, AdmStage::reader, "ADM PCM payload limit cannot hold one frame");
    return static_cast<std::uint32_t>(std::min<std::size_t>(capacity, std::numeric_limits<std::uint32_t>::max()));
}

SignalId adm_signal(const SceneElement& element) {
    if (const auto* object = std::get_if<MonoObject>(&element.content))
        return object->signal;
    return std::get<AdmDirectSpeaker>(element.content).signal;
}

} // namespace

struct AdmSerialReader::Impl {
    AdmSerialOptions options;
    XmlLimits xml_limits;
    std::uint32_t max_frames;

    // Continuous metadata, present while locked.
    std::optional<State> state;
    std::shared_ptr<const ParsedDocument> document;
    std::optional<CompiledTimeline> timeline;
    std::shared_ptr<const AdmMetadata> metadata;
    std::map<SignalId, std::optional<std::uint32_t>> tracks;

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
    };
    std::map<std::uint32_t, Part> parts;
    std::size_t part_bytes{};
    std::optional<std::vector<Track>> part_transport; // The latest selected transport.
    std::uint32_t chunk_count{};                      // numMetadataChunks of the flow.
    // The divided frame being received.
    struct Pending {
        std::uint64_t counter;
        std::optional<std::string> flow;
        ExactSeconds start, duration;
        AdmSerialTimeReference reference;
        std::uint32_t last;
        bool contiguous; // With the previous frame.
    };
    std::optional<Pending> pending;

    void forget_chunks() noexcept {
        parts.clear();
        part_bytes = 0;
        part_transport.reset();
        chunk_count = 0;
        pending.reset();
    }

    explicit Impl(AdmSerialOptions o)
        : options(std::move(o)),
          xml_limits{options.limits.max_axml_bytes, options.limits.max_xml_depth, options.limits.max_xml_nodes,
                     options.limits.max_graph_depth, options.limits.max_expanded_paths,
                     options.limits.max_time_digits, options.limits.max_xml_expanded_name_bytes},
          max_frames(frame_capacity(options.channels, options.limits)), epoch(options.epoch) {}

    void unlock() noexcept {
        state.reset();
        document.reset();
        timeline.reset();
        metadata.reset();
        tracks.clear();
    }

    void compile(bool rebuild, const State* previous, const ExactSeconds& programme_start, std::uint64_t start,
                 std::uint32_t count, const XmlTreeNode& root) {
        const auto& limits = options.limits;
        const PcmFormat pcm{options.sample_rate, options.channels, 32, start + count, true, 0};
        const auto bind = [&](bool parse) {
            if (parse) {
                auto axml = serialize(*state, limits.max_axml_bytes);
                auto rows = chna(*state, root);
                try {
                    document = std::make_shared<const ParsedDocument>(
                        parse_document(std::move(axml), rows, xml_limits));
                } catch (const XmlError& error) {
                    fail(public_kind(error.kind), AdmStage::xml,
                         std::string("accumulated S-ADM metadata: ") + error.what());
                }
            }
            try {
                return compile_presentation(document, pcm, options.programme_id, {limits.max_binding_work});
            } catch (const BindingError& error) {
                fail(public_kind(error.kind), AdmStage::binding, error.what());
            }
        };
        // Local block times need the object clocks of a binding. Start from
        // the previous ones and bind again if the actual users differ.
        if (rebuild)
            localise(*state, programme_start, timeline ? channel_clocks(timeline->presentation()) : Clocks{});
        auto presentation = bind(rebuild);
        auto clocks = channel_clocks(presentation);
        if (rebuild && localise(*state, programme_start, clocks)) {
            presentation = bind(true);
            clocks = channel_clocks(presentation);
        }
        if (rebuild) {
            const ExactSeconds position(start, options.sample_rate);
            // Resolve actual channel users with the same binding as file ADM.
            // If history changes the document, bind the retained snapshot.
            const bool changed = previous &&
                carry_predecessors(*state, *previous, clocks, channel_clocks(timeline->presentation()),
                                    position, xml_limits);
            if (prune(*state, clocks, position, xml_limits) || changed)
                presentation = bind(true);
        }
        try {
            timeline = compile_timeline(std::move(presentation),
                                        {limits.max_compiled_blocks, limits.max_compiled_items,
                                         limits.max_endpoint_checks, limits.max_frame_metadata_bytes});
        } catch (const BindingError& error) {
            fail(public_kind(error.kind), AdmStage::timeline, error.what());
        }
        // The timeline and its metadata now own this interval. Keep only
        // what a following update can still reach before merging its blocks.
        prune(*state, clocks, ExactSeconds(start + count, options.sample_rate), xml_limits);
        metadata = make_metadata(*timeline);
        tracks.clear();
        for (const auto& element : metadata->elements)
            tracks.try_emplace(element.signal, element.physical_track);
    }

    AdmSerialFrame push(std::string_view text) {
        try {
            return apply_frame(text);
        } catch (const XmlError& error) {
            fail(public_kind(error.kind), AdmStage::xml, error.what(), error.where);
        }
    }

    AdmSerialFrame apply_frame(std::string_view text) {
        const auto root = read_xml_tree(text, xml_limits);
        auto frame = read_frame(root, xml_limits, options);
        if (frame.header.type == AdmSerialFrameType::divided)
            return apply_chunk(root, frame, text.size());
        // Another frame type ends the flow's chunk sequence.
        forget_chunks();
        return present(root, frame, frame.header.type != AdmSerialFrameType::intermediate);
    }

    // A chunk of a divided frame. Chunks of one frame share its counter,
    // flow, times and numMetadataChunks and arrive in index order; the last
    // index holds the dynamic metadata and ends the frame.
    AdmSerialFrame apply_chunk(const XmlTreeNode& root, Frame& frame, std::size_t bytes) {
        const auto& header = frame.header;
        const bool same_flow = counter && flow == header.flow_id;
        if (same_flow && reference != header.time_reference)
            invalid(root, "timeReference changes within a flow");
        if (pending && pending->counter == header.counter && pending->flow == header.flow_id) {
            if (pending->start != frame.start || pending->duration != frame.duration ||
                pending->reference != header.time_reference || chunk_count != header.chunk_count)
                invalid(root, "chunks of one divided frame disagree on its times or numMetadataChunks");
            if (*header.chunk <= pending->last)
                invalid(root, "divided frame chunk repeated or out of order");
        } else {
            if (same_flow && *counter == header.counter)
                invalid(root, "divided frame chunk after the frame's last chunk");
            const bool contiguous = same_flow && *counter + 1 == header.counter && end == frame.start;
            // The flow's numMetadataChunks should stay the same (Table 11);
            // a frame that does not continue the previous one starts over.
            if (contiguous && chunk_count && chunk_count != header.chunk_count)
                invalid(root, "numMetadataChunks changes within a flow");
            if (!contiguous || !chunk_count) {
                forget_chunks();
                chunk_count = header.chunk_count;
            }
            pending = Pending{header.counter, header.flow_id, frame.start, frame.duration,
                              header.time_reference, 0, contiguous};
        }
        pending->last = *header.chunk;

        Part part;
        if (frame.afe) {
            XmlTreeNode afe = *frame.afe;
            canonical_namespace(afe, frame.afe->uri);
            part.attributes = std::move(afe.attributes);
            part.elements = std::move(afe.children);
        }
        if (frame.transport)
            part_transport = frame.transport;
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

        // The last chunk. Every static chunk received since the flow became
        // contiguous makes a complete frame; before that, continuous metadata
        // stands in for chunks not yet received.
        const bool contiguous = pending->contiguous;
        pending.reset();
        bool all = true;
        for (std::uint32_t i = 1; i < chunk_count; ++i)
            all = all && parts.contains(i);
        const bool continuous = state && contiguous;
        if (!all && !continuous) {
            frame.transport.reset();
            frame.afe = nullptr;
            return present(root, frame, false);
        }
        XmlTreeNode shell;
        shell.uri = adm_uri;
        shell.local = "audioFormatExtended";
        shell.where = frame.afe ? frame.afe->where : root.where;
        XmlTreeNode combined = shell;
        std::set<std::string> ids;
        std::set<std::pair<std::string, std::string>> unkeyed;
        const auto add = [&](const std::vector<XmlTreeNode>& elements) {
            for (const auto& element : elements) {
                const auto* attribute = element.uri == adm_uri ? id_attribute(element.local) : nullptr;
                if (attribute) {
                    if (const auto* id = element.attribute(attribute))
                        ids.insert(key(canonical_adm_id(element.local, *id, element.where)));
                } else {
                    unkeyed.emplace(element.uri, element.local);
                }
                combined.children.push_back(element);
            }
        };
        for (const auto& [index, kept] : parts) {
            if (!kept.attributes.empty())
                combined.attributes = kept.attributes;
            add(kept.elements);
        }
        if (!part.attributes.empty())
            combined.attributes = part.attributes;
        add(part.elements);
        if (!all) {
            // Channel formats are dynamic: they come from the chunks alone.
            if (combined.attributes.empty())
                combined.attributes = state->afe_attributes;
            for (const auto& [id, element] : state->elements)
                if (!ids.contains(id))
                    combined.children.push_back(element);
            for (const auto& element : state->others)
                if (!unkeyed.contains({element.uri, element.local}))
                    combined.children.push_back(element);
            if (!part_transport)
                part_transport = state->transport;
        }
        if (!part_transport)
            invalid(root, "divided frames lack a transportTrackFormat");
        frame.transport = part_transport;
        frame.afe = &shell;
        frame.combined = std::move(combined);
        return present(root, frame, true);
    }

    AdmSerialFrame present(const XmlTreeNode& root, Frame& frame, bool complete) {
        const auto& header = frame.header;
        const bool same_flow = counter && flow == header.flow_id;
        // BS.2125-1 Table 9: timeReference is fixed for an entire flow.
        if (same_flow && reference != header.time_reference)
            invalid(root, "timeReference changes within a flow");
        const bool contiguous = same_flow && *counter + 1 == header.counter && end == frame.start;
        const bool continuous = state && contiguous;
        if (complete && !frame.transport)
            invalid(root, "a complete frame lacks a transportTrackFormat");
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

        AdmSerialFrame result{header, {}, {}};
        result.header.start_sample = start;
        result.header.sample_count = count;
        if (state) {
            const auto* history = previous && programme_start == origin ? &*previous : nullptr;
            compile(rebuild, history, programme_start, static_cast<std::uint64_t>(start), count, root);
            result.status = continuous || !pushed ? AdmSerialStatus::presented : AdmSerialStatus::resynchronised;
            waiting = false;
        } else {
            result.status = AdmSerialStatus::waiting;
            waiting = true;
        }
        // The scenes of a frame that does not continue the previous one, or
        // that moves the sample clock to another programme start, start a
        // new epoch.
        if (pushed && (!contiguous || programme_start != origin))
            ++epoch;
        origin = programme_start;
        pushed = true;
        counter = header.counter;
        flow = header.flow_id;
        reference = header.time_reference;
        end = frame.start + frame.duration;
        start_sample = start;
        sample_count = count;
        consumed = 0;
        result.epoch = epoch;
        return result;
    }

    std::shared_ptr<const SceneFrame> read(const float* interleaved, std::uint32_t frames) {
        if (consumed == sample_count)
            return {};
        if (frames == 0 || !interleaved)
            fail(AdmErrorKind::invalid_argument, AdmStage::reader, "S-ADM read requires PCM and positive capacity");
        const auto position = start_sample + consumed;
        auto count = std::min({frames, sample_count - consumed, max_frames});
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
        std::set<SignalId> signals;
        for (const auto& element : data.elements)
            signals.insert(adm_signal(element));
        const std::size_t channels = options.channels;
        for (const auto signal : signals) {
            SignalPlane plane{signal, std::vector<float>(count)};
            if (const auto track = tracks.at(signal)) {
                const std::size_t channel = *track - 1;
                for (std::size_t i = 0; i < count; ++i)
                    plane.samples[i] = interleaved[i * channels + channel];
            }
            data.planes.push_back(std::move(plane));
        }
        auto result = SceneFrame::create(data);
        if (!result)
            fail(AdmErrorKind::invalid_data, AdmStage::reader,
                 "S-ADM PCM or metadata produced an invalid scene frame (FrameError " +
                     std::to_string(static_cast<unsigned>(result.error)) + ")");
        consumed += count;
        return std::move(result.frame);
    }
};

AdmSerialReader::AdmSerialReader(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
AdmSerialReader::~AdmSerialReader() noexcept = default;

std::unique_ptr<AdmSerialReader> AdmSerialReader::create(AdmSerialOptions options) {
    if (options.sample_rate == 0 || options.channels == 0)
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "S-ADM reader requires a sample rate and PCM tracks");
    const auto& l = options.limits;
    for (const auto value : {l.max_axml_bytes, l.max_xml_expanded_name_bytes, l.max_xml_nodes, l.max_xml_depth,
                             l.max_graph_depth, l.max_expanded_paths, l.max_time_digits, l.max_binding_work,
                             l.max_compiled_blocks, l.max_compiled_items, l.max_endpoint_checks,
                             l.max_frame_metadata_bytes, l.max_pcm_bytes_per_read})
        if (value == 0)
            fail(AdmErrorKind::invalid_argument, AdmStage::reader, "ADM reader limits must be positive");
    return std::unique_ptr<AdmSerialReader>(new AdmSerialReader(std::make_unique<Impl>(std::move(options))));
}

AdmSerialFrame AdmSerialReader::push(std::string_view frame) {
    auto& state = *impl_;
    if (state.consumed != state.sample_count)
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, "S-ADM frame pushed before the previous PCM was read");
    try {
        return state.push(frame);
    } catch (...) {
        reset();
        throw;
    }
}

std::shared_ptr<const SceneFrame> AdmSerialReader::read(const float* interleaved, std::uint32_t max_frames) {
    return impl_->read(interleaved, max_frames);
}

std::uint32_t AdmSerialReader::remaining() const noexcept { return impl_->sample_count - impl_->consumed; }

void AdmSerialReader::reset() noexcept {
    auto& state = *impl_;
    state.unlock();
    state.forget_chunks();
    state.counter.reset();
    state.pushed = true;
    state.sample_count = state.consumed = 0;
}

std::shared_ptr<const AdmMetadata> AdmSerialReader::metadata() const noexcept { return impl_->metadata; }

} // namespace ooa
