// SPDX-License-Identifier: Apache-2.0
#include "ooa/adm_reader.hpp"

#include "bw64_source.hpp"
#include "reader_detail.hpp"
#include "serial_delivery.hpp"

#include <adm/document.hpp>
#include <adm/elements/audio_programme.hpp>
#include <adm/elements/audio_object.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <istream>
#include <iterator>
#include <limits>
#include <map>
#include <set>
#include <utility>

namespace ooa {
namespace adm_detail {

void validate_object_controls(AdmObjectControls& controls) {
    AdmObjectControls normalized;
    for (auto& [id, edits] : controls) {
        std::string key;
        try {
            key = adm::formatId(adm::parseAudioObjectId(id));
        } catch (const std::bad_alloc&) {
            throw;
        } catch (const std::exception&) {
            throw AdmReaderError({AdmErrorKind::invalid_argument, AdmStage::reader, "invalid audioObjectID: " + id});
        }
        if (edits.empty())
            throw AdmReaderError({AdmErrorKind::invalid_argument, AdmStage::reader,
                                  "empty control group for " + key});
        auto& target = normalized[key];
        for (const auto& [parameter, value] : edits) {
            if (parameter < AdmParameter::gain || parameter > AdmParameter::z || !std::isfinite(value) ||
                (parameter == AdmParameter::mute && value != 0 && value != 1) ||
                (parameter == AdmParameter::gain && value < 0))
                throw AdmReaderError({AdmErrorKind::invalid_argument, AdmStage::reader,
                                      "invalid ADM control value for " + id});
            if (!target.emplace(parameter, value).second)
                throw AdmReaderError({AdmErrorKind::invalid_argument, AdmStage::reader,
                                      "duplicate control for " + key});
        }
    }
    controls = std::move(normalized);
}

void validate_matrix_variables(const std::optional<AdmMatrixVariables>& variables) {
    if (!variables) return;
    for (const auto& [name, value] : *variables) {
        if (name.empty() || name.find_first_of("+- \t\r\n") == 0 ||
            name.find_last_of(" \t\r\n") == name.size() - 1 || !xml_number(value))
            throw AdmReaderError({AdmErrorKind::invalid_argument, AdmStage::reader,
                                  "expected a Matrix variable name and finite decimal value"});
    }
}

AdmErrorKind public_kind(XmlErrorKind kind) {
    switch (kind) {
    case XmlErrorKind::invalid: return AdmErrorKind::invalid_data;
    case XmlErrorKind::unsupported: return AdmErrorKind::unsupported;
    case XmlErrorKind::resource_limit: return AdmErrorKind::resource_limit;
    }
    std::terminate();
}

AdmErrorKind public_kind(BindingErrorKind kind) {
    switch (kind) {
    case BindingErrorKind::missing_programme: return AdmErrorKind::missing_programme;
    case BindingErrorKind::missing_track:
    case BindingErrorKind::invalid:
    case BindingErrorKind::contradictory: return AdmErrorKind::invalid_data;
    case BindingErrorKind::ambiguous: return AdmErrorKind::ambiguous_binding;
    case BindingErrorKind::unsupported: return AdmErrorKind::unsupported;
    case BindingErrorKind::resource_limit: return AdmErrorKind::resource_limit;
    case BindingErrorKind::invalid_request: return AdmErrorKind::invalid_argument;
    }
    std::terminate();
}

namespace {

std::optional<std::string> time_text(const std::optional<SourceTime>& time) {
    return time ? std::optional(time->text) : std::nullopt;
}

} // namespace

std::vector<AdmProgrammeInfo> programme_infos(const ParsedDocument& document) {
    std::vector<AdmProgrammeInfo> programmes;
    for (const auto& programme : document.definitions->getElements<adm::AudioProgramme>()) {
        auto id = adm::formatId(programme->get<adm::AudioProgrammeId>());
        const auto& source = document.elements.at(id);
        programmes.push_back({std::move(id), programme->get<adm::AudioProgrammeName>().get(),
                              time_text(source.start), time_text(source.end)});
    }
    return programmes;
}

std::shared_ptr<AdmMetadata> make_metadata(const CompiledTimeline& timeline, bool report_chna_rows) {
    const auto& bound = timeline.presentation();
    const auto& document = *bound.document;
    auto metadata = std::make_shared<AdmMetadata>();
    metadata->diffuse = timeline.diffuse();
    for (const auto& group : bound.complementary_groups)
        metadata->complementary_groups.push_back({group.members, group.chosen});
    metadata->sample_rate = bound.source.sample_rate;
    metadata->channels = bound.source.channels;
    metadata->bits_per_sample = bound.source.bits_per_sample;
    metadata->floating_point = bound.source.floating_point;
    metadata->valid_bits_per_sample = bound.source.signal_bits();
    metadata->source_frames = bound.source.frame_count;
    metadata->readable_frames = bound.readable_frames;
    metadata->declared_programme_frames = bound.declared_frames;
    metadata->selected_programme = bound.programme;
    metadata->explicit_version = document.explicit_version;
    if (!document.axml.empty()) {
        metadata->xml_carrier = AdmXmlCarrier::axml;
        metadata->axml = std::shared_ptr<const std::string>(bound.document, &document.axml);
    }
    metadata->programmes = programme_infos(document);
    metadata->interactions = bound.interactions;
    metadata->elements.reserve(bound.items.size());
    for (const auto& item : bound.items) {
        AdmElementSource element;
        element.element = item.element;
        element.signal = item.signal;
        if (item.content) {
            element.content = AdmPathOccurrence{item.content->id, item.content->occurrence};
        }
        element.object_path.reserve(item.objects.size());
        for (const auto& node : item.objects) {
            element.object_path.push_back(
                {node.id, node.occurrence,
                 node.alternative.empty() ? std::nullopt : std::optional<std::string>(node.alternative)});
        }
        element.pack_path = item.pack_path;
        element.pack_instance = item.pack_instance;
        element.slot = item.slot;
        element.channel_id = bound.channels.at(item.channel_index).id;
        element.uid = item.uid;
        element.matrix_channel_id = item.matrix_channel_id;
        element.matrix_encode_pack_id = item.matrix_encode_pack_id;
        element.matrix_terms = item.matrix_terms;
        element.matrix_blocks = item.matrix_blocks;
        element.matrix_buses = item.matrix_buses;
        if (!report_chna_rows) {
            for (auto& term : element.matrix_terms) term.chna_row.reset();
            for (auto& bus : element.matrix_buses)
                for (auto& term : bus.matrix_terms) term.chna_row.reset();
        }
        if (item.track) {
            element.physical_track = item.track->track_index;
            if (report_chna_rows) element.chna_row = item.track->row;
        }
        metadata->elements.push_back(std::move(element));
    }
    return metadata;
}

} // namespace adm_detail

namespace {

using namespace adm_detail;

using SourceName = std::optional<std::string>;

std::string source_name(const std::filesystem::path& path) {
    const auto utf8 = path.u8string();
    return {utf8.begin(), utf8.end()};
}

AdmErrorKind public_kind(Bw64ErrorKind kind) {
    switch (kind) {
    case Bw64ErrorKind::corrupt: return AdmErrorKind::invalid_data;
    case Bw64ErrorKind::unsupported: return AdmErrorKind::unsupported;
    case Bw64ErrorKind::resource_limit: return AdmErrorKind::resource_limit;
    case Bw64ErrorKind::io: return AdmErrorKind::io;
    case Bw64ErrorKind::invalid_argument: return AdmErrorKind::invalid_argument;
    }
    std::terminate();
}

[[noreturn]] void fail(AdmErrorKind kind, AdmStage stage, const SourceName& source,
                       const char* message, XmlLocation where = {}) {
    AdmDiagnostic diagnostic{kind, stage, message, source, {}, {}, {}, where.chna_row};
    if (where.line != 0) {
        diagnostic.byte_offset = where.byte;
        diagnostic.xml_line = where.line;
        diagnostic.xml_column = where.column;
    }
    throw AdmReaderError(std::move(diagnostic));
}

template <class Operation>
decltype(auto) with_container(const SourceName& source, Operation&& operation) {
    try {
        return std::forward<Operation>(operation)();
    } catch (const Bw64Error& error) {
        throw AdmReaderError({public_kind(error.kind), AdmStage::container, error.what(), source,
                              error.offset, {}, {}, {}});
    }
}

template <class Operation>
decltype(auto) with_binding(AdmStage stage, const SourceName& source, Operation&& operation) {
    try {
        return std::forward<Operation>(operation)();
    } catch (const BindingError& error) {
        fail(public_kind(error.kind), stage, source, error.what(), error.where);
    }
}

Bw64Limits container_limits(const AdmReaderLimits& limits, const SourceName& source) {
    const std::array<std::size_t, 17> all_limits{
        limits.max_axml_bytes, limits.max_xml_expanded_name_bytes, limits.max_xml_nodes,
        limits.max_xml_depth, limits.max_graph_depth, limits.max_expanded_paths,
        limits.max_time_digits, limits.max_binding_work, limits.max_compiled_blocks,
        limits.max_compiled_items, limits.max_endpoint_checks, limits.max_frame_metadata_bytes,
        limits.max_container_chunks, limits.max_chna_slots, limits.max_ds64_entries,
        limits.max_pcm_bytes_per_read, limits.max_matrix_delay_bytes};
    if (std::ranges::find(all_limits, std::size_t{0}) != all_limits.end()) {
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, source,
             "ADM reader limits must be positive");
    }
    return {limits.max_axml_bytes, limits.max_chna_slots, limits.max_ds64_entries, limits.max_container_chunks};
}

std::uint32_t frame_capacity(const PcmFormat& format, std::size_t signals, const AdmReaderLimits& limits,
                             const SourceName& source) {
    const std::size_t channels = format.channels;
    const std::size_t encoded = channels * (format.bits_per_sample / 8);
    const std::size_t interleaved = channels * sizeof(float);
    const std::size_t planar = 2 * std::max(channels + 1, signals) * sizeof(float);
    const auto capacity = limits.max_pcm_bytes_per_read / (encoded + interleaved + planar);
    if (capacity == 0) {
        fail(AdmErrorKind::resource_limit, AdmStage::reader, source,
             "ADM PCM payload limit cannot hold one frame");
    }
    return static_cast<std::uint32_t>(
        std::min<std::size_t>(capacity, std::numeric_limits<std::uint32_t>::max()));
}

AdmXmlCarrier select_carrier(const Bw64Source& input, AdmXmlCarrier requested, const SourceName& source,
                             const std::optional<std::string>& transport = {}) {
    using enum AdmXmlCarrier;
    if (transport) {
        if (transport->find_first_not_of(" \t\r\n") == std::string::npos ||
            (requested != none && requested != sxml))
            fail(AdmErrorKind::invalid_argument, AdmStage::container, source, "transport selection requires SXML and an ID");
        requested = sxml;
    }
    if (requested == none) {
        if (input.axml()) return axml;
        if (input.has_bxml()) return bxml;
        return input.has_sxml() ? sxml : none;
    }
    if (requested != axml && requested != bxml && requested != sxml)
        fail(AdmErrorKind::invalid_argument, AdmStage::container, source, "invalid file XML carrier");
    if ((requested == axml && !input.axml()) || (requested == bxml && !input.has_bxml()) ||
        (requested == sxml && !input.has_sxml()))
        fail(AdmErrorKind::unsupported, AdmStage::container, source, "requested XML carrier is absent");
    return requested;
}

ParsedDocument read_document(Bw64Source& input, AdmXmlCarrier carrier, const AdmReaderLimits& limits,
                            const SourceName& source) {
    auto axml = input.take_axml();
    if (carrier == AdmXmlCarrier::bxml)
        axml = with_container(source, [&] { return input.read_bxml(); });
    if (axml && axml->empty()) {
        fail(AdmErrorKind::invalid_data, AdmStage::xml, source, "ADM AXML chunk is empty");
    }
    if (!input.has_chna()) {
        fail(AdmErrorKind::unsupported, AdmStage::container, source, "ADM input lacks a CHNA chunk");
    }
    if (!axml && input.chna().empty()) {
        fail(AdmErrorKind::unsupported, AdmStage::container, source,
             "ADM input has neither AXML nor CHNA track assignments");
    }
    const XmlLimits xml_limits{limits.max_axml_bytes, limits.max_xml_depth, limits.max_xml_nodes,
        limits.max_graph_depth, limits.max_expanded_paths, limits.max_time_digits,
        limits.max_xml_expanded_name_bytes};
    try {
        return parse_document(std::move(axml).value_or(std::string{}), input.chna(), xml_limits);
    } catch (const XmlError& error) {
        fail(public_kind(error.kind), AdmStage::xml, source, error.what(), error.where);
    }
}

CompiledTimeline prepare_timeline(Bw64Source& input, AdmReaderOptions& options,
                                  const SourceName& source) {
    const auto& limits = options.limits;
    auto document = std::make_shared<const ParsedDocument>(read_document(input, options.xml_carrier, limits, source));
    auto presentation = with_binding(AdmStage::binding, source, [&] {
        return compile_presentation(std::move(document), input.format(),
                                    std::move(options.programme_id), {limits.max_binding_work, limits.max_time_digits},
                                    options.complementary_objects, nullptr, options.matrix_variables,
                                    options.matrix_fir, options.object_controls);
    });
    return with_binding(AdmStage::timeline, source, [&] {
        return compile_timeline(std::move(presentation),
                                {limits.max_compiled_blocks, limits.max_compiled_items,
                                 limits.max_endpoint_checks, limits.max_frame_metadata_bytes});
    });
}

template<class Operation>
auto with_serial_xml(Bw64Source& input, const SourceName& source, const SxmlEntry& entry,
                     AdmSerialReader& reader, Operation operation) {
    const auto xml = with_container(source, [&] { return input.read_xml(entry); });
    auto& origin = SerialDelivery::xml_origin(reader);
    origin = entry.offset;
    try {
        return operation(xml);
    } catch (const AdmReaderError& failure) {
        auto detail = failure.diagnostic();
        detail.source = source;
        if (detail.byte_offset && !input.sxml_compressed()) *detail.byte_offset += origin;
        else detail.byte_offset = origin;
        throw AdmReaderError(std::move(detail));
    }
}

// Discover the interfaces before a host can select one. SXML chunk sizes
// and sample offsets are checked, but neither binding nor PCM is needed.
template<class Input>
std::vector<AdmTransportInfo> file_transports(Input&& data, const AdmReaderLimits& limits, const SourceName& source) {
    auto input = with_container(source, [&] {
        return Bw64Source(std::forward<Input>(data), container_limits(limits, source));
    });
    select_carrier(input, AdmXmlCarrier::sxml, source);
    const auto entries = with_container(source, [&] { return input.index_sxml(); });
    AdmSerialOptions options;
    options.limits = limits;
    auto reader = SerialDelivery::for_file(std::move(options), input.format(), {}, {});
    std::vector<AdmTransportInfo> result;
    for (const auto& entry : entries) {
        if (with_serial_xml(input, source, entry, *reader, [&](std::string_view xml) {
                return SerialDelivery::transports(*reader, xml, result);
            })) return result;
    }
    fail(AdmErrorKind::invalid_data, AdmStage::timeline, source, "incomplete divided SXML frame");
}

// PCM tracks are numbered consecutively in input order. Only the first
// container supplies scene descriptions and the SXML restart index.
class FileInputs {
    struct Part {
        SourceName name;
        Bw64Source pcm;

        template<class Input>
        Part(Input&& data, SourceName source, const Bw64Limits& limits)
            : name(std::move(source)), pcm(with_container(name, [&] {
                  return Bw64Source(std::forward<Input>(data), limits);
              })) {}
    };
public:
    template<class Input>
    FileInputs(Input&& data, SourceName source, const Bw64Limits& limits) {
        format_ = files_.emplace_back(std::forward<Input>(data), std::move(source), limits).pcm.format();
    }

    FileInputs(std::vector<AdmFileTransport> inputs, Bw64Limits limits) {
        constexpr auto max_tracks = std::numeric_limits<std::uint16_t>::max();
        if (inputs.size() < 2)
            fail(AdmErrorKind::invalid_argument, AdmStage::reader, {}, "multiple SXML inputs require at least two files");
        if (inputs.size() > max_tracks)
            fail(AdmErrorKind::resource_limit, AdmStage::reader, {}, "too many SXML inputs");
        for (auto& input : inputs) {
            if (!files_.empty()) limits = files_.back().pcm.remaining_container_limits();
            auto& [name, pcm] = files_.emplace_back(std::move(input.stream), std::move(input.transport_id), limits);
            const auto& format = pcm.format();
            if (files_.size() == 1) {
                select_carrier(pcm, AdmXmlCarrier::sxml, name);
                format_ = format;
                format_.channels = 0;
            } else if (format.sample_rate != format_.sample_rate || format.frame_count != format_.frame_count ||
                       format.bits_per_sample != format_.bits_per_sample || format.valid_bits != format_.valid_bits ||
                       format.floating_point != format_.floating_point) {
                fail(AdmErrorKind::invalid_data, AdmStage::container, name,
                     "SXML inputs differ in sample rate, duration or PCM representation");
            }
            if (format.channels > max_tracks - format_.channels)
                fail(AdmErrorKind::resource_limit, AdmStage::container, name, "too many combined SXML tracks");
            (void)pcm.take_axml();
            layouts_.push_back({*name, format.channels, pcm.has_chna()});
            for (auto& row : pcm.take_chna()) {
                row.track_index += format_.channels;
                combined_chna_.push_back(std::move(row));
            }
            format_.channels += format.channels;
        }
    }

    auto& primary() { return files_.front().pcm; }
    const SourceName& source() const { return files_.front().name; }

    AdmXmlCarrier select(AdmXmlCarrier requested, const std::optional<std::string>& transport) {
        if (!layouts_.empty()) return AdmXmlCarrier::sxml;
        const auto carrier = select_carrier(primary(), requested, source(), transport);
        if (carrier == AdmXmlCarrier::sxml) (void)primary().take_axml();
        return carrier;
    }

    std::unique_ptr<AdmSerialReader> serial(AdmSerialOptions options, std::vector<std::string> complementary,
                                            bool matrix_fir = false) const {
        options.transports = layouts_;
        const auto rows = layouts_.empty() ? files_.front().pcm.chna() : std::span<const ChnaEntry>(combined_chna_);
        return SerialDelivery::for_file(std::move(options), format_, rows, std::move(complementary), matrix_fir);
    }

    std::uint32_t capacity(const AdmReaderLimits& limits, std::size_t signals) const {
        // The widest file can hit the encoded scratch limit first. Plan the
        // common window before advancing any file, including inactive tracks.
        auto count = frame_capacity(format_, signals, limits, source());
        for (const auto& file : files_)
            count = static_cast<std::uint32_t>(std::min<std::size_t>(count, file.pcm.read_capacity()));
        return count;
    }

    void seek(std::uint64_t sample) {
        for (auto& [name, pcm] : files_)
            with_container(name, [&] { pcm.seek(sample); });
    }

    std::span<const PcmBlock> read(std::uint64_t position, std::uint32_t count) {
        // One matrix row may span several files. Keep the interleaved slices
        // side by side until all sources have delivered the same interval.
        interleaved_.resize(std::size_t{count} * format_.channels);
        blocks_.clear();
        std::uint32_t offset{};
        for (auto& [name, pcm] : files_) {
            const auto channels = pcm.format().channels;
            const auto slice = std::span(interleaved_).subspan(std::size_t{count} * offset, std::size_t{count} * channels);
            with_container(name, [&] {
                if (pcm.position() != position || (files_.size() > 1 && pcm.needs_seek()))
                    pcm.seek(position);
                if (pcm.read(slice) != count)
                    fail(AdmErrorKind::io, AdmStage::container, name, "short ADM PCM read");
            });
            blocks_.push_back({slice.data(), channels, offset});
            offset += channels;
        }
        return blocks_;
    }

private:
    std::deque<Part> files_;
    PcmFormat format_;
    std::vector<AdmTransportLayout> layouts_;
    std::vector<ChnaEntry> combined_chna_;
    std::vector<float> interleaved_;
    std::vector<PcmBlock> blocks_;
};

AdmCatalogue serial_catalogue(FileInputs& files, const AdmReaderLimits& limits,
                              std::optional<std::string> transport_id = {}) {
    auto& input = files.primary();
    const auto& source = files.source();
    const auto entries = with_container(source, [&] { return input.index_sxml(); });
    AdmSerialOptions options;
    options.limits = limits;
    options.transport_id = std::move(transport_id);
    auto reader = files.serial(std::move(options), {});
    for (const auto& entry : entries) {
        auto catalogue = with_serial_xml(input, source, entry, *reader, [&](std::string_view xml) {
            return SerialDelivery::catalogue(*reader, xml);
        });
        if (catalogue) return std::move(*catalogue);
    }
    fail(AdmErrorKind::invalid_data, AdmStage::timeline, source, "incomplete divided SXML frame");
}

// File snapshots may replace matrix gains, timing and delays. Retain the
// identity of each input even if terms are reordered or recur across blocks.
bool same_sources(const AdmElementSource& a, const AdmElementSource& b) {
    if (!a.matrix_buses.empty() || !b.matrix_buses.empty()) {
        // SerialEncoders has already checked every physical input, including
        // the dormant buses. Only the identity of the output must also match.
        const auto output = [](const AdmElementSource& row) {
            return std::tie(row.element, row.signal, row.content, row.object_path, row.pack_path, row.pack_instance,
                            row.slot, row.channel_id, row.matrix_channel_id, row.matrix_encode_pack_id);
        };
        return !a.matrix_buses.empty() && !b.matrix_buses.empty() && output(a) == output(b);
    }
    if (a == b) return true;
    if (a.matrix_terms.empty() || b.matrix_terms.empty()) return false;
    const auto identity = [](const AdmElementSource& row) {
        auto result = row;
        result.matrix_blocks.clear();
        auto& terms = result.matrix_terms;
        // Serial input checks all encoder sources, including unused buses.
        // A new decode matrix may use a different subset of those buses.
        if (terms.front().encoding) {
            terms.clear();
            return result;
        }
        for (auto& t : terms) {
            t.delay_samples = 0;
            t.gain = t.coefficient_gain = t.start_coefficient_gain = t.phase_degrees = 0;
        }
        std::ranges::sort(terms, [](const auto& x, const auto& y) {
            return std::tie(x.channel_id, x.uid) < std::tie(y.channel_id, y.uid);
        });
        terms.erase(std::unique(terms.begin(), terms.end()), terms.end());
        return result;
    };
    return identity(a) == identity(b);
}

// A file is one continuous programme. The scan establishes its duration,
// signal bindings and decorrelation requirements before a renderer opens.
// A file request must be usable on at least one selected path. SXML
// permissions may change between snapshots without changing the binding.
void match_controls(AdmObjectControls& pending, const AdmMetadata& snapshot) {
    if (pending.empty()) return;
    for (const auto& element : snapshot.elements) {
        for (const auto& node : element.object_path) {
            const auto request = pending.find(node.id);
            if (request == pending.end()) continue;
            const auto& key = node.alternative_value_set ? *node.alternative_value_set : node.id;
            const auto ranges = snapshot.interactions.find(key);
            if (ranges == snapshot.interactions.end()) continue;
            std::erase_if(request->second, [&](const auto& control) { return ranges->second.contains(control.first); });
            if (request->second.empty()) pending.erase(request);
            if (pending.empty()) return;
        }
    }
}

void require_controls_matched(const AdmObjectControls& pending) {
    if (!pending.empty())
        throw AdmReaderError({AdmErrorKind::invalid_argument, AdmStage::binding,
                              "requested control unavailable for " + pending.begin()->first});
}

// Keep the index, the delivery cursor and an optional FIR preview cursor.
class SerialFile {
    struct Start {
        std::uint64_t sample{};
        std::size_t entry{};
    };
    struct Restart {
        std::uint64_t usable_from;
        Start begin;
    };
    struct Cursor {
        std::unique_ptr<AdmSerialReader> reader;
        std::size_t next{};
        std::uint64_t end{};
        std::shared_ptr<const AdmMetadata> snapshot;
    };
public:
    SerialFile(FileInputs& files, AdmReaderOptions options, DelayPlan& delays, MatrixFir* fir)
        : files_(files), input_(files.primary()), source_(files.source()), options_(std::move(options)),
          entries_(with_container(source_, [&] { return input_.index_sxml(); })) {
        auto scan = begin(options_.epoch);
        auto pending = options_.object_controls;
        Start previous_full;
        while (scan.next < entries_.size()) {
            const Start here{scan.end, scan.next};
            const auto type = advance(scan);
            if (type != AdmSerialFrameType::intermediate && type != AdmSerialFrameType::divided) {
                const auto replay = SerialDelivery::replay(*scan.reader);
                if (replay != SerialDelivery::Replay::keep)
                    restarts_.push_back({here.sample, replay == SerialDelivery::Replay::here ? here : previous_full});
                previous_full = here;
            }
            const auto info = scan.reader->metadata();
            match_controls(pending, *info);
            if (fir) fir->include(*info);
            include_delays(delays, *info);
            // The opening binding is the identity contract for the file.
            // Drop its alias to the full XML graph once the scan moves on.
            if (!first_) {
                first_.emplace(*info);
                first_->axml.reset();
            }
            diffuse_ |= info->diffuse;
            SerialDelivery::skip(*scan.reader, scan.reader->remaining());
        }
        require_controls_matched(pending);
        seek(0, options_.epoch);
    }

    const auto& snapshot() const noexcept { return cursor_.snapshot; }

    void seek(std::uint64_t position, std::uint64_t epoch) {
        auto candidate = locate(position, epoch);
        capture(candidate);
        files_.seek(position);
        cursor_ = std::move(candidate);
    }

    // Recompute intermediate samples on their original document clocks.
    // Keep the published reader position intact if an input callback fails.
    void prime_buses(MatrixHistory& history, std::uint64_t at, std::uint64_t end,
                     std::uint64_t epoch, std::uint32_t capacity) {
        auto replay = locate(at, epoch);
        while (at < end) {
            if (!replay.reader->remaining()) advance(replay);
            const auto count = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(end - at, std::min(capacity, replay.reader->remaining())));
            history.append(files_.read(at, count), count, replay.reader->metadata().get(), static_cast<std::int64_t>(at));
            SerialDelivery::skip(*replay.reader, count);
            at += count;
        }
    }

    void prepare(std::uint64_t position, std::uint64_t epoch) {
        if (!cursor_.reader) seek(position, epoch);
        if (!cursor_.reader->remaining()) {
            try {
                advance(cursor_);
                capture(cursor_);
            } catch (...) {
                // A failed document invalidates serial history. Rebuild
                // from the committed position if the caller retries.
                cursor_ = {};
                throw;
            }
        }
    }

    PlannedFrame plan(std::uint64_t position, std::uint32_t frames) const {
        return SerialDelivery::timeline(*cursor_.reader).plan_frame(
            static_cast<std::int64_t>(position), std::min(frames, cursor_.reader->remaining()));
    }

    void commit(std::uint32_t frames) noexcept { SerialDelivery::skip(*cursor_.reader, frames); }
    void undo(const SceneFrame& frame) noexcept { SerialDelivery::undo(*cursor_.reader, frame); }

    // The right wing can cross several XML snapshots. Keep its reader
    // separate so future metadata is never published to the current caller.
    void encode(MatrixFir& fir, std::uint64_t at, std::uint64_t end, std::uint64_t epoch) {
        if (!preview_.reader || preview_.end - preview_.reader->remaining() != at)
            preview_ = locate(at, epoch);
        while (at < end) {
            if (!preview_.reader->remaining()) {
                try {
                    advance(preview_);
                } catch (...) {
                    preview_ = {};
                    throw;
                }
            }
            const auto count = static_cast<std::uint32_t>(
                std::min<std::uint64_t>(end - at, preview_.reader->remaining()));
            fir.encode(*preview_.reader->metadata(), static_cast<std::int64_t>(at), count);
            SerialDelivery::skip(*preview_.reader, count);
            at += count;
        }
    }

private:
    Cursor locate(std::uint64_t position, std::uint64_t epoch) {
        // At a trimmed EOF keep the last readable snapshot. A restart
        // can require a preceding full frame to initialise motion.
        const auto target = position && position == first_->readable_frames ? position - 1 : position;
        const auto after = std::ranges::upper_bound(restarts_, target, {}, &Restart::usable_from);
        auto candidate = begin(epoch);
        if (after != restarts_.begin()) {
            const auto& start = std::prev(after)->begin;
            candidate.next = start.entry;
            candidate.end = start.sample;
        }
        do {
            advance(candidate);
            const auto start = candidate.end - candidate.reader->remaining();
            SerialDelivery::skip(*candidate.reader, static_cast<std::uint32_t>(
                std::min(position, candidate.end) - start));
        } while (candidate.end <= target && candidate.next < entries_.size());
        return candidate;
    }

    Cursor begin(std::uint64_t epoch) const {
        AdmSerialOptions options;
        options.programme_id = options_.programme_id;
        options.transport_id = options_.transport_id;
        options.matrix_variables = options_.matrix_variables;
        options.object_controls = options_.object_controls;
        options.epoch = epoch;
        options.limits = options_.limits;
        Cursor cursor;
        cursor.reader = files_.serial(std::move(options), options_.complementary_objects, options_.matrix_fir);
        return cursor;
    }

    [[noreturn]] void reject(const SxmlEntry& entry, AdmErrorKind kind, AdmStage stage, const char* message) const {
        throw AdmReaderError({kind, stage, message, source_, entry.offset, {}, {}, {}});
    }

    AdmSerialFrameType advance(Cursor& cursor) {
        while (cursor.next < entries_.size()) {
            const auto& entry = entries_[cursor.next++];
            const auto frame = with_serial_xml(input_, source_, entry, *cursor.reader, [&](std::string_view xml) {
                return cursor.reader->push(xml);
            });
            if (entry.samples != frame.header.sample_count)
                reject(entry, AdmErrorKind::invalid_data, AdmStage::timeline, "SXML sample count differs from frame duration");
            if (frame.status == AdmSerialStatus::partial) continue;
            if (!entry.samples || frame.header.start_sample != static_cast<std::int64_t>(cursor.end))
                reject(entry, AdmErrorKind::invalid_data, AdmStage::timeline, "SXML frame is off the file sample clock");
            if (frame.status != AdmSerialStatus::presented)
                reject(entry, AdmErrorKind::invalid_data, AdmStage::timeline, "SXML requires a continuous synchronised flow");
            const auto active = cursor.reader->metadata();
            if (first_ && (active->selected_programme != first_->selected_programme ||
                           active->declared_programme_frames != first_->declared_programme_frames ||
                           !std::ranges::equal(active->elements, first_->elements, same_sources) ||
                           active->complementary_groups != first_->complementary_groups))
                reject(entry, AdmErrorKind::unsupported, AdmStage::binding, "changing SXML programme or bindings");
            cursor.end += entry.samples;
            return frame.header.type;
        }
        reject(entries_.back(), AdmErrorKind::invalid_data, AdmStage::timeline, "incomplete divided SXML frame");
    }

    void capture(Cursor& cursor) const {
        auto snapshot = std::make_shared<AdmMetadata>(*cursor.reader->metadata());
        snapshot->xml_carrier = AdmXmlCarrier::sxml;
        snapshot->xml_compressed = input_.sxml_compressed();
        snapshot->serial_documents = entries_.size();
        snapshot->serial_document = cursor.next;
        snapshot->diffuse = diffuse_;
        cursor.snapshot = std::move(snapshot);
    }

    FileInputs& files_;
    Bw64Source& input_;
    const SourceName& source_;
    AdmReaderOptions options_;
    std::vector<SxmlEntry> entries_;
    std::vector<Restart> restarts_;
    bool diffuse_{};
    std::optional<AdmMetadata> first_;
    Cursor cursor_;
    Cursor preview_;
};

} // namespace

struct AdmReader::Impl {
    Impl(FileInputs&& inputs, AdmReaderOptions options)
        : files(std::move(inputs)), epoch(options.epoch) {
        if (options.matrix_fir && !options.matrix_variables) options.matrix_variables.emplace();
        validate_matrix_variables(options.matrix_variables);
        validate_object_controls(options.object_controls);
        if (options.matrix_fir) fir.emplace();
        auto& input = files.primary();
        const auto delay_budget = options.limits.max_matrix_delay_bytes;
        DelayPlan delays;
        options.xml_carrier = files.select(options.xml_carrier, options.transport_id);
        if (options.xml_carrier == AdmXmlCarrier::sxml) {
            serial.emplace(files, options, delays, fir ? &*fir : nullptr);
            metadata = serial->snapshot();
        } else {
            timeline.emplace(prepare_timeline(input, options, files.source()));
            auto info = make_metadata(*timeline);
            match_controls(options.object_controls, *info);
            require_controls_matched(options.object_controls);
            info->xml_carrier = options.xml_carrier;
            info->xml_compressed = input.bxml_compressed();
            metadata = std::move(info);
            if (fir) fir->include(*metadata);
            include_delays(delays, *metadata);
        }
        bindings = index_bindings(*metadata);
        max_frames = files.capacity(options.limits, bindings.size());
        if (fir && fir->active()) {
            max_frames = fir->capacity(delay_budget, max_frames);
            fir->set_end(metadata->readable_frames);
            fir->allocate(max_frames);
        } else {
            fir.reset();
            history.prepare(delays, delay_budget, false);
        }
    }

    FileInputs files;
    std::uint32_t max_frames;
    std::optional<CompiledTimeline> timeline;
    std::optional<SerialFile> serial;
    std::shared_ptr<const AdmMetadata> metadata;
    std::uint64_t epoch;
    std::uint64_t position{};
    SignalBindings bindings;
    MatrixHistory history;
    std::optional<MatrixFir> fir;
    std::optional<std::uint64_t> history_end;

    // Move each stage's right edge only once on sequential reads. A seek
    // rebuilds both wings, starting with the oldest needed encoded sample.
    void prepare_fir(std::uint32_t count) {
        const auto length = metadata->readable_frames;
        const auto ahead = [length](std::uint64_t n, MatrixFir::Reach reach) {
            return n + std::min(length - n, reach.future);
        };
        const auto behind = [](std::uint64_t n, MatrixFir::Reach reach) {
            return n - std::min(n, reach.past);
        };
        const bool sequential = history_end == position;
        history_end.reset();
        auto bus = sequential ? ahead(position, fir->encoded) : behind(position, fir->encoded);
        auto raw = sequential ? ahead(bus, fir->raw) : behind(bus, fir->raw);
        const auto end = ahead(position + count, fir->encoded);
        while (bus < end) {
            const auto step = static_cast<std::uint32_t>(std::min<std::uint64_t>(end - bus, max_frames));
            const auto input_end = ahead(bus + step, fir->raw);
            while (raw < input_end) {
                const auto batch = static_cast<std::uint32_t>(
                    std::min<std::uint64_t>(input_end - raw, max_frames));
                fir->push(files.read(raw, batch), raw, batch);
                raw += batch;
            }
            if (fir->has_buses()) {
                if (serial) serial->encode(*fir, bus, bus + step, epoch);
                else fir->encode(*metadata, static_cast<std::int64_t>(bus), step);
            }
            bus += step;
        }
        history_end = position + count;
    }

    // Metadata restart points do not limit physical PCM lookback. A seek
    // or a failed C view publication can resume from any sample.
    void prime() {
        if (!history.depth() || history_end == position) return;
        history_end.reset();
        history.rewind();
        auto at = position - std::min<std::uint64_t>(position, history.depth());
        if (history.has_bus_history() && at < position) {
            serial->prime_buses(history, at, position, epoch, max_frames);
        } else {
            while (at < position) {
                const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(position - at, max_frames));
                history.append(files.read(at, count), count);
                at += count;
            }
        }
        history_end = position;
    }

    PlannedFrame plan(std::uint32_t frames) const {
        return with_binding(AdmStage::timeline, files.source(), [&] {
            if (serial) return serial->plan(position, frames);
            return timeline->plan_frame(static_cast<std::int64_t>(position), frames);
        });
    }
};

AdmReaderError::AdmReaderError(AdmDiagnostic diagnostic)
    : std::runtime_error(diagnostic.message), diagnostic_(std::move(diagnostic)) {}
AdmReaderError::~AdmReaderError() noexcept = default;

AdmReader::AdmReader(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}
AdmReader::~AdmReader() noexcept = default;

// No I/O or allocation on a failed host delivery. The next read realigns PCM.
void adm_detail::SerialDelivery::undo(AdmReader& reader, const SceneFrame& frame,
                                      std::shared_ptr<const AdmMetadata> previous) noexcept {
    auto& state = *reader.impl_;
    if (state.serial) {
        state.serial->undo(frame);
        state.metadata = std::move(previous);
    }
    state.position = static_cast<std::uint64_t>(frame.data().info.start_sample);
}

std::vector<AdmTransportInfo> AdmReader::read_transports(const std::filesystem::path& path,
                                                         const AdmReaderLimits& limits) {
    return file_transports(path, limits, source_name(path));
}

std::vector<AdmTransportInfo> AdmReader::read_transports(std::unique_ptr<std::istream> stream,
                                                         const AdmReaderLimits& limits) {
    return file_transports(std::move(stream), limits, std::nullopt);
}

AdmCatalogue AdmReader::read_catalogue(const std::filesystem::path& path,
                                       const AdmReaderLimits& limits, AdmXmlCarrier xml_carrier,
                                       std::optional<std::string> transport_id) {
    const SourceName source(source_name(path));
    FileInputs files(path, source, container_limits(limits, source));
    auto& input = files.primary();
    const auto carrier = files.select(xml_carrier, transport_id);
    if (carrier == AdmXmlCarrier::sxml)
        return serial_catalogue(files, limits, std::move(transport_id));
    const auto document = read_document(input, carrier, limits, source);
    const auto& format = input.format();
    return {format.sample_rate, format.channels, format.bits_per_sample, format.frame_count,
            programme_infos(document), default_programme_id(document), {}};
}

AdmCatalogue AdmReader::read_multi_catalogue(std::vector<AdmFileTransport> inputs, const AdmReaderLimits& limits) {
    FileInputs files(std::move(inputs), container_limits(limits, {}));
    return serial_catalogue(files, limits);
}

std::unique_ptr<AdmReader> AdmReader::open_multi(std::vector<AdmFileTransport> inputs, AdmReaderOptions options) {
    if (options.transport_id ||
        (options.xml_carrier != AdmXmlCarrier::none && options.xml_carrier != AdmXmlCarrier::sxml))
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, {},
             "multiple inputs require SXML without single transport selection");
    FileInputs files(std::move(inputs), container_limits(options.limits, {}));
    return std::unique_ptr<AdmReader>(new AdmReader(std::make_unique<Impl>(std::move(files), std::move(options))));
}

std::unique_ptr<AdmReader> AdmReader::open(const std::filesystem::path& path,
                                          AdmReaderOptions options) {
    const SourceName source(source_name(path));
    FileInputs files(path, source, container_limits(options.limits, source));
    return std::unique_ptr<AdmReader>(new AdmReader(std::make_unique<Impl>(std::move(files), std::move(options))));
}

std::unique_ptr<AdmReader> AdmReader::open(std::unique_ptr<std::istream> stream,
                                          AdmReaderOptions options) {
    FileInputs files(std::move(stream), {}, container_limits(options.limits, {}));
    return std::unique_ptr<AdmReader>(new AdmReader(std::make_unique<Impl>(std::move(files), std::move(options))));
}

std::uint64_t AdmReader::position() const noexcept { return impl_->position; }
std::shared_ptr<const AdmMetadata> AdmReader::metadata() const noexcept { return impl_->metadata; }

void AdmReader::seek(std::uint64_t sample, std::uint64_t new_epoch) {
    if (sample > impl_->metadata->readable_frames) {
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, impl_->files.source(),
             "ADM seek is past readable EOF");
    }
    if (impl_->serial) {
        impl_->serial->seek(sample, new_epoch);
        impl_->metadata = impl_->serial->snapshot();
    } else {
        impl_->files.seek(sample);
    }
    impl_->position = sample;
    impl_->epoch = new_epoch;
}

std::shared_ptr<const SceneFrame> AdmReader::read(std::uint32_t max_frames) {
    auto& state = *impl_;
    if (max_frames == 0) {
        fail(AdmErrorKind::invalid_argument, AdmStage::reader, state.files.source(),
             "ADM read requires positive frame capacity");
    }
    const auto remaining = state.metadata->readable_frames - state.position;
    if (!remaining) return {};
    const auto count = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(std::min(max_frames, state.max_frames), remaining));
    if (state.serial) state.serial->prepare(state.position, state.epoch);
    auto plan = state.plan(count);
    SceneFrameData data;
    data.info = {state.epoch, state.metadata->sample_rate, static_cast<std::int64_t>(state.position),
                 plan.sample_count, {}};
    data.elements = std::move(plan.elements);
    std::span<const PcmBlock> pcm;
    if (state.fir) {
        state.prepare_fir(plan.sample_count);
    } else {
        state.prime();
        pcm = state.files.read(state.position, plan.sample_count);
    }
    const auto& current = state.serial ? state.serial->snapshot() : state.metadata;
    read_planes(data, state.bindings, *current, pcm, state.history, state.fir ? &*state.fir : nullptr);
    auto result = SceneFrame::create(data);
    if (!result) {
        throw std::logic_error("compiled ADM timeline produced an invalid scene frame (FrameError " +
                               std::to_string(static_cast<unsigned>(result.error)) + ")");
    }
    if (state.history.depth()) {
        state.history_end.reset();
        state.history.append(pcm, plan.sample_count, current.get(), static_cast<std::int64_t>(state.position));
        state.history_end = state.position + plan.sample_count;
    }
    if (state.serial) {
        state.serial->commit(plan.sample_count);
        state.metadata = state.serial->snapshot();
    }
    state.position += plan.sample_count;
    return std::move(result.frame);
}

} // namespace ooa
