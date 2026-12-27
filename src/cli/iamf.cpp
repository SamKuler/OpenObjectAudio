// SPDX-License-Identifier: Apache-2.0
#include "iamf.hpp"
#include "../iamf/obu.hpp"
#include "../container/pcm_edits.hpp"
#include "../container/sample_time.hpp"
#include <ooa/iamf_mp4.hpp>
#include <ooa/oar_renderer.hpp>
#include <boost/program_options/errors.hpp>
#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>
#include <variant>

namespace cli {
namespace fs = std::filesystem;
using json::array;
using json::object;
using json::value;
using namespace ooa;

namespace {
// IAMF section 3.7.6. Select the scalable input layer for the actual
// playback system. Headphones use each element's rendering mode.
struct Target {
    OarTarget output;
    std::optional<std::uint32_t> sound_system;
};
const std::map<std::string, Target> targets{
    {"1.0", {OarTarget::mono, 12}}, {"2.0", {OarTarget::stereo, 0}},
    {"3.1.2", {OarTarget::surround_3_1_2, 11}}, {"5.1", {OarTarget::surround_5_1, 1}},
    {"5.1.2", {OarTarget::surround_5_1_2, 2}}, {"5.1.4", {OarTarget::surround_5_1_4, 3}},
    {"7.1", {OarTarget::surround_7_1, 8}}, {"7.1.2", {OarTarget::surround_7_1_2, 10}},
    {"7.1.4", {OarTarget::surround_7_1_4, 9}}, {"7.1.5.4", {OarTarget::surround_7_1_5_4, 14}},
    {"9.1.6", {OarTarget::surround_9_1_6, 13}}, {"10.2.9.3", {OarTarget::surround_10_2_9_3, 7}},
    {"system-e", {OarTarget::system_e, 4}}, {"system-f", {OarTarget::system_f, 5}},
    {"system-g", {OarTarget::system_g, 6}}, {"binaural", {OarTarget::binaural, std::nullopt}}};
constexpr std::size_t chunk_bytes = 1 << 20;

const char *name(IamfElementType type) {
    return type == IamfElementType::channel_based ? "channel_based"
           : type == IamfElementType::scene_based ? "scene_based"
                                                  : "object_based";
}
const char *name(IamfStage stage) {
    static constexpr const char *names[] = {"obu", "codec", "element", "binding"};
    return names[static_cast<int>(stage)];
}
const char *name(IamfStatus status) {
    static constexpr const char *names[] = {"ok",          "need_input",     "end_of_stream", "invalid_data",
                                            "unsupported", "resource_limit", "invalid_state", "not_found"};
    return names[static_cast<int>(status)];
}
const char *name(IamfAnimation animation) {
    return animation == IamfAnimation::step ? "step" : animation == IamfAnimation::linear ? "linear" : "bezier";
}
const char *name(IamfParameterType type) {
    return type == IamfParameterType::mix_gain ? "mix_gain" : type == IamfParameterType::polar ? "polar" : "cartesian";
}
template <class T> value optional(const std::optional<T> &v) { return v ? value(*v) : value(nullptr); }

object diagnostic_row(const IamfDiagnostic &d, const char *operation) {
    return {{"type", "diagnostic"},
            {"operation", operation},
            {"format", "iamf"},
            {"stage", name(d.stage)},
            {"status", name(d.status)},
            {"byte_offset", d.byte_offset},
            {"element_id", optional(d.element_id)},
            {"decoder_error", d.decoder_error},
            {"message", d.message}};
}
[[noreturn]] void fail(const IamfDiagnostic &d, const char *operation) {
    emit(std::cerr, diagnostic_row(d, operation));
    throw std::runtime_error(std::string(operation) + ": " + d.message);
}

IamfMp4File read_mp4(std::ifstream &file) {
    file.clear();
    file.seekg(0, std::ios::end);
    const auto size = static_cast<std::uint64_t>(file.tellg());
    return read_iamf_mp4(size, [&](std::uint64_t offset, std::span<std::uint8_t> out) {
        file.clear();
        file.seekg(static_cast<std::streamoff>(offset));
        file.read(reinterpret_cast<char *>(out.data()), static_cast<std::streamsize>(out.size()));
        return file.gcount() == static_cast<std::streamsize>(out.size());
    });
}

const char *name(IamfMp4Status status) {
    static constexpr const char *names[] = {"ok", "not_mp4", "no_iamf_track", "invalid_data", "unsupported", "read_error"};
    return names[static_cast<int>(status)];
}

// Map descriptor diagnostics into the file: 'iacb' followed by the first
// sample in MP4, or the current sequence's header in a raw file.
struct DescriptorPlacement {
    bool mp4{};
    std::uint64_t offset{}, size{}, first_sample{};
    std::uint64_t file_offset(std::uint64_t at) const {
        if (!mp4) return offset + at;
        return at < size ? offset + at : first_sample + (at - size);
    }
};
std::uint32_t initial_entry_index(const IamfMp4Track &track) {
    return track.samples.empty() ? 0 : track.samples.front().entry;
}
DescriptorPlacement placement_of(const IamfMp4Track &track, const IamfMp4SampleEntry &entry) {
    const auto end = entry.descriptors_offset + entry.descriptors.size();
    return {true, entry.descriptors_offset, entry.descriptors.size(),
            track.samples.empty() ? end : track.samples.front().offset};
}

struct Catalogue;

// A new IA sequence starts at a non-redundant sequence header in a raw
// stream (§3.4) or a change of sample entry on an IAMF track (§6.2.2).
class Input {
  public:
    Input(const fs::path &path, std::optional<unsigned> stream, const char *operation)
        : file_(path, std::ios::binary), operation_(operation) {
        if (!file_) throw std::runtime_error("cannot open " + path.string());
        if (is_iamf(path)) {
            if (stream.value_or(0) != 0) throw boost::program_options::error("a raw IAMF file has one stream, 0");
            return;
        }
        auto mp4 = read_mp4(file_);
        if (mp4.status != IamfMp4Status::ok) {
            emit(std::cerr, {{"type", "diagnostic"}, {"operation", "open"}, {"format", "iamf-mp4"},
                             {"status", name(mp4.status)}, {"byte_offset", mp4.error_offset}, {"message", mp4.message}});
            throw std::runtime_error("IAMF in MP4: " + mp4.message);
        }
        movie_timescale_ = mp4.movie_timescale;
        const auto it = stream ? std::ranges::find(mp4.tracks, *stream, &IamfMp4Track::index) : mp4.tracks.begin();
        if (it == mp4.tracks.end()) {
            // An IAMF track that cannot be read reports why; any other track is the wrong stream.
            const auto summary = std::ranges::find(mp4.all_tracks, *stream, &IamfMp4TrackSummary::index);
            if (summary != mp4.all_tracks.end() && summary->iamf) {
                emit(std::cerr, {{"type", "diagnostic"}, {"operation", "open"}, {"format", "iamf-mp4"},
                                 {"status", name(summary->status)}, {"byte_offset", summary->error_offset},
                                 {"message", summary->message}});
                throw std::runtime_error("IAMF in MP4: " + summary->message);
            }
            std::string available;
            for (const auto &t : mp4.tracks) available += (available.empty() ? "" : ", ") + std::to_string(t.index);
            throw boost::program_options::error("stream " + std::to_string(*stream) + " is not an IAMF track; IAMF tracks: " +
                                                available);
        }
        track_ = std::move(*it);
        entry_ = initial_entry_index(*track_);
    }

    // Starts the next IA sequence; false after the last.
    bool next_sequence() {
        if (!track_) {
            raw_start_ = buffer_offset_ + cursor_;
            return !unread().empty() || !file_.eof();
        }
        if (sequences_++ && run_end_ >= track_->samples.size()) return false;
        const auto &samples = track_->samples;
        run_first_ = next_ = run_end_;
        if (!samples.empty()) entry_ = samples[run_first_].entry;
        while (run_end_ < samples.size() && samples[run_end_].entry == entry_) ++run_end_;
        descriptors_sent_ = false;
        starts_.clear();
        std::uint64_t at = descriptors().size();
        for (auto i = run_first_; i < run_end_; ++i) {
            starts_.push_back(at);
            at += samples[i].size;
        }
        return true;
    }
    // The sample entry of the current sequence.
    std::uint32_t entry() const { return entry_; }

    Catalogue catalogue();

    // Valid until the next read. An empty view ends this sequence.
    std::span<const std::uint8_t> read() {
        if (!track_) return raw_chunk();
        buffer_.clear();
        if (!descriptors_sent_) {
            buffer_ = descriptors();
            descriptors_sent_ = true;
        }
        // Submit exactly one MP4 sample per push. The selected unit must
        // complete before any bytes from the next sample reach the reader.
        if (next_ < run_end_) append_sample(track_->samples[next_++], buffer_);
        return buffer_;
    }

    std::size_t samples_read() const { return next_; }
    const IamfMp4Track *track() const { return track_ ? &*track_ : nullptr; }
    unsigned stream() const { return track_ ? track_->index : 0; }
    std::uint32_t movie_timescale() const { return movie_timescale_; }

    // IAMF §6.2.2: start trim occupies media time, end trim does not.
    // The track clock can round the endpoint. Count each run in the selected
    // presentation's frame size and read its last TU for the exact end trim.
    mp4::PcmTimeline movie_timeline(std::uint32_t rate, std::uint32_t first_block, std::uint32_t presentation) {
        const auto &samples = track_->samples;
        std::vector<std::uint32_t> blocks(track_->entries.size());
        blocks[entry_] = first_block;
        std::int64_t available = 0;
        std::vector<std::uint8_t> data;
        for (std::size_t first = 0, i = 0; i < samples.size(); ++i) {
            if (i + 1 < samples.size() && samples[i + 1].entry == samples[i].entry) continue;
            auto &block = blocks[samples[i].entry];
            if (!block) block = frame_size(track_->entries[samples[i].entry], presentation);
            data.clear();
            const auto padding = append_sample(samples[i], data);
            if (padding > block) throw std::runtime_error("invalid final IAMF audio frame");
            available += static_cast<std::int64_t>(i + 1 - first) * block - static_cast<std::int64_t>(padding);
            first = i + 1;
        }
        return {*track_, movie_timescale_, rate, available};
    }

    // The file offset of a byte of the current IA sequence.
    std::uint64_t file_offset(std::uint64_t at) const {
        if (!track_) return raw_start_ + at;
        if (at < descriptors().size() || starts_.empty()) return track_->entries[entry_].descriptors_offset + at;
        const auto i = sample_at(at);
        return track_->samples[i].offset + (at - starts_[i - run_first_]);
    }
    // The container sample holding a byte of the current IA sequence.
    std::size_t sample_at(std::uint64_t at) const {
        const auto it = std::ranges::upper_bound(starts_, at);
        return run_first_ + (it == starts_.begin() ? 0 : static_cast<std::size_t>(it - starts_.begin() - 1));
    }

  private:
    const std::vector<std::uint8_t> &descriptors() const { return track_->entries[entry_].descriptors; }

    std::span<const std::uint8_t> unread() const { return std::span(buffer_).subspan(cursor_); }
    void refill() {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(cursor_));
        buffer_offset_ += cursor_;
        cursor_ = 0;
        const auto at = buffer_.size();
        // Apply the same prefix limit regardless of the file alignment of
        // the current sequence. Complete a partial chunk before growing it.
        const auto count = chunk_bytes - at % chunk_bytes;
        buffer_.resize(at + count);
        file_.read(reinterpret_cast<char *>(buffer_.data() + at), static_cast<std::streamsize>(count));
        if (file_.bad()) throw std::runtime_error("IAMF read failed");
        buffer_.resize(at + static_cast<std::size_t>(file_.gcount()));
    }
    std::span<const std::uint8_t> raw_chunk() {
        // Scan only OBU boundaries. Retain a split OBU or the next header
        // for the following read, even if many sequences share one buffer.
        for (;;) {
            const auto bytes = unread();
            std::size_t length = 0;
            while (length < bytes.size()) {
                iamf_detail::Obu obu;
                const auto framing = iamf_detail::frame_obu(bytes.subspan(length), obu);
                if (framing == iamf_detail::Framing::need_more && !file_.eof()) break;
                if (framing != iamf_detail::Framing::complete) {
                    length = bytes.size(); // IamfReader diagnoses malformed or truncated OBUs.
                    break;
                }
                const auto offset = buffer_offset_ + cursor_ + length;
                if (obu.type == iamf_detail::obu_sequence_header && !(obu.flags & 4) && offset != raw_start_) {
                    if (!length) return {};
                    break;
                }
                // §5.1 permits a redundant first set on joining a stream.
                // §5.2 requires explicit descriptors at a change of configuration.
                if (raw_start_ && offset < descriptors_end_ && (obu.flags & 4))
                    fail({IamfStage::obu, IamfStatus::invalid_data, offset, {}, 0,
                          "redundant descriptor in a new IA configuration"}, operation_);
                length += obu.size();
            }
            if (length || file_.eof()) {
                cursor_ += length;
                return bytes.first(length);
            }
            refill();
        }
    }

    static std::uint32_t frame_size(const IamfMp4SampleEntry &entry, std::uint32_t presentation) {
        IamfDescriptors d;
        IamfDiagnostic error;
        if (describe_iamf(entry.descriptors, true, d, error) != IamfStatus::ok) {
            error.byte_offset += entry.descriptors_offset;
            fail(error, "render");
        }
        if (auto reason = iamf_detail::presentation_precheck(d, presentation)) {
            reason->byte_offset += entry.descriptors_offset;
            fail(*reason, "render");
        }
        const auto &p = *std::ranges::find(d.presentations, presentation, &IamfPresentationDescriptor::id);
        const auto id = p.sub_mixes.front().elements.front().element_id;
        const auto &e = *std::ranges::find(d.elements, id, &IamfElementDescriptor::id);
        return std::ranges::find(d.codecs, e.codec_config_id, &IamfCodecDescriptor::id)->samples_per_frame;
    }

    // IAMF §6.2.5. Validate framing inside the physical sample: a split OBU
    // could otherwise be completed by bytes from the next sample.
    std::uint64_t append_sample(const IamfMp4Sample &s, std::vector<std::uint8_t> &chunk) {
        const auto at = chunk.size();
        chunk.resize(at + s.size);
        file_.clear();
        file_.seekg(static_cast<std::streamoff>(s.offset));
        file_.read(reinterpret_cast<char *>(chunk.data() + at), static_cast<std::streamsize>(s.size));
        if (file_.gcount() != static_cast<std::streamsize>(s.size)) throw std::runtime_error("MP4 sample read failed");
        auto bytes = std::span<const std::uint8_t>(chunk).subspan(at);
        std::optional<iamf_detail::AudioTrim> trim;
        auto invalid = [&](const char *message, IamfStatus status = IamfStatus::invalid_data) {
            const auto offset = bytes.empty() ? s.offset : s.offset + s.size - bytes.size();
            fail({IamfStage::obu, status, offset, {}, 0, message}, operation_);
        };
        while (!bytes.empty()) {
            iamf_detail::Obu obu;
            const auto framing = iamf_detail::frame_obu(bytes, obu);
            if (framing == iamf_detail::Framing::too_large)
                invalid("OBU larger than 2 MB", IamfStatus::resource_limit);
            if (framing != iamf_detail::Framing::complete) invalid("invalid OBU in IAMF sample");
            if (obu.type == iamf_detail::obu_temporal_delimiter)
                invalid("temporal delimiter in IAMF sample");
            if (iamf_detail::audio_frame(obu.type)) {
                if (trim && *trim != obu.trim) invalid("inconsistent trim in IAMF sample");
                trim = obu.trim;
            }
            bytes = bytes.subspan(obu.size());
        }
        if (!trim) invalid("IAMF sample without audio");
        return trim->end;
    }
    std::ifstream file_;
    const char *operation_;
    std::vector<std::uint8_t> buffer_;
    std::size_t cursor_{};
    std::uint64_t buffer_offset_{}, raw_start_{}, descriptors_end_{};
    std::optional<IamfMp4Track> track_;
    std::vector<std::uint64_t> starts_; // Sequence offset of each sample of the run.
    std::uint32_t movie_timescale_{};
    bool descriptors_sent_{};
    std::size_t sequences_{}, run_first_{}, run_end_{}, next_{};
    std::uint32_t entry_{};
};

bool same_elements(const std::vector<IamfElementInfo> &a, const std::vector<IamfElementInfo> &b) {
    return std::ranges::equal(a, b, [](const IamfElementInfo &x, const IamfElementInfo &y) {
        return x.id == y.id && x.type == y.type && x.channels == y.channels && x.sample_rate == y.sample_rate &&
               x.samples_per_frame == y.samples_per_frame && x.loudspeaker_layout == y.loudspeaker_layout &&
               x.expanded_loudspeaker_layout == y.expanded_loudspeaker_layout &&
               x.sub_mix == y.sub_mix && x.headphones_rendering_mode == y.headphones_rendering_mode &&
               x.binaural_filter_profile == y.binaural_filter_profile &&
               x.mix_gain_parameter_id == y.mix_gain_parameter_id &&
               x.position_parameter_id == y.position_parameter_id && x.gain_offset_db == y.gain_offset_db;
    });
}

// The descriptors and, for each mix presentation, why IamfReader would not
// decode it: iamf_presentation_support(), a reader configured for that
// presentation on the descriptor OBUs, so libiamf's IA profile checks count as
// well. OAR can render a subset of the channel elements the reader delivers.
// Diagnostics carry file offsets.
struct Catalogue {
    IamfDescriptors descriptors;
    std::vector<std::uint8_t> head; // The descriptor OBUs.
    DescriptorPlacement placement;
    std::map<std::uint32_t, std::optional<IamfDiagnostic>> refusals;

    std::optional<IamfDiagnostic> refusal(std::uint32_t id) const {
        const auto it = refusals.find(id);
        return it == refusals.end() ? support(id) : it->second;
    }
    std::optional<IamfDiagnostic> support(std::uint32_t id) const {
        auto reason = iamf_presentation_support(head, {.mix_presentation_id = id});
        if (reason) reason->byte_offset = placement.file_offset(reason->byte_offset);
        return reason;
    }
    std::optional<IamfDiagnostic> render_refusal(const IamfPresentationDescriptor &p) const {
        if (auto reason = support(p.id)) return reason;
        for (const auto &sub : p.sub_mixes) {
            for (const auto &mix : sub.elements) {
                // Reader configuration has already resolved the element IDs.
                const auto &e = *std::ranges::find(descriptors.elements, mix.element_id, &IamfElementDescriptor::id);
                if (e.type != IamfElementType::channel_based) continue;
                const auto &codec = *std::ranges::find(descriptors.codecs, e.codec_config_id, &IamfCodecDescriptor::id);
                if (auto reason = iamf_detail::oar_channel_refusal(e, codec))
                    return IamfDiagnostic{IamfStage::binding, IamfStatus::unsupported,
                                          placement.file_offset(descriptors.descriptor_bytes), e.id, 0, *reason};
            }
        }
        return std::nullopt;
    }
    IamfDiagnostic missing_presentation() const {
        return {IamfStage::obu, IamfStatus::invalid_data, placement.file_offset(descriptors.descriptor_bytes),
                {}, 0, "no mix presentation"};
    }
};

// The catalogue of an IA sequence's leading bytes; the descriptor diagnostic
// when they are malformed or end inside the descriptors.
std::variant<Catalogue, IamfDiagnostic> catalogue_of(std::span<const std::uint8_t> bytes, bool at_end,
                                                     const DescriptorPlacement &placement) {
    Catalogue catalogue;
    IamfDiagnostic d;
    const auto status = describe_iamf(bytes, at_end, catalogue.descriptors, d);
    if (status != IamfStatus::ok) {
        d.status = status;
        d.byte_offset = placement.file_offset(d.byte_offset);
        return d;
    }
    const auto head = bytes.first(catalogue.descriptors.descriptor_bytes);
    catalogue.head.assign(head.begin(), head.end());
    catalogue.placement = placement;
    for (const auto &p : catalogue.descriptors.presentations) catalogue.refusals[p.id] = catalogue.render_refusal(p);
    return catalogue;
}

Catalogue Input::catalogue() {
    // Leave the descriptor prefix in place for the single-sequence reader.
    for (;;) {
        auto result = track_ ? catalogue_of(descriptors(), true, placement_of(*track_, track_->entries[entry_]))
                             : catalogue_of(unread(), file_.eof(), {false, raw_start_});
        if (auto *catalogue = std::get_if<Catalogue>(&result)) {
            descriptors_end_ = raw_start_ + catalogue->descriptors.descriptor_bytes;
            return std::move(*catalogue);
        }
        const auto &d = std::get<IamfDiagnostic>(result);
        if (d.status != IamfStatus::need_input) fail(d, operation_);
        if (unread().size() > IamfReaderConfig{}.max_buffered_bytes)
            fail({IamfStage::obu, IamfStatus::resource_limit, raw_start_, {}, 0,
                  "incomplete descriptors beyond the buffer limit"}, operation_);
        refill();
    }
}

array labels(const std::vector<IamfLabel> &values) {
    array out;
    for (const auto &l : values) out.push_back(object{{"language", l.language}, {"text", l.text}});
    return out;
}
object codec_row(const IamfCodecDescriptor &c) {
    return {{"type", "codec_config"},
            {"codec_config_id", c.id},
            {"codec", c.codec},
            {"samples_per_frame", c.samples_per_frame},
            {"roll_distance", c.roll_distance},
            {"sample_rate", optional(c.sample_rate)},
            {"sample_size", optional(c.sample_size)}};
}
object element_row(const IamfElementDescriptor &e, const IamfDescriptors &all) {
    const auto codec = std::ranges::find(all.codecs, e.codec_config_id, &IamfCodecDescriptor::id);
    array substreams, layer_layouts;
    for (auto s : e.substreams) substreams.push_back(s);
    for (auto l : e.layer_layouts) layer_layouts.push_back(l);
    return {{"type", "audio_element"},
            {"element_id", e.id},
            {"element_type", name(e.type)},
            {"codec_config_id", e.codec_config_id},
            {"codec", codec == all.codecs.end() ? value(nullptr) : value(codec->codec)},
            {"substreams", std::move(substreams)},
            {"channels", e.channels},
            {"layers", e.type == IamfElementType::channel_based ? value(e.layers) : value(nullptr)},
            {"layer_layouts", e.type == IamfElementType::channel_based ? value(std::move(layer_layouts)) : value(nullptr)},
            {"loudspeaker_layout", optional(e.loudspeaker_layout)},
            {"expanded_loudspeaker_layout", optional(e.expanded_loudspeaker_layout)}};
}
object presentation_row(const IamfPresentationDescriptor &p, const Catalogue &catalogue) {
    array sub_mixes;
    for (const auto &sub : p.sub_mixes) {
        array elements, layouts;
        for (const auto &e : sub.elements) {
            array annotations;
            for (const auto &a : e.annotations) annotations.push_back(value(a));
            elements.push_back(object{{"element_id", e.element_id},
                                      {"annotations", std::move(annotations)},
                                      {"headphones_rendering_mode", e.headphones_rendering_mode},
                                      {"binaural_filter_profile", e.binaural_filter_profile},
                                      {"mix_gain_parameter_id", e.mix_gain_parameter_id},
                                      {"default_mix_gain_db", e.default_mix_gain_db}});
        }
        for (const auto &l : sub.layouts)
            layouts.push_back(object{{"layout_type", l.layout_type}, {"sound_system", optional(l.sound_system)}});
        sub_mixes.push_back(object{{"elements", std::move(elements)},
                                   {"output_mix_gain_parameter_id", sub.output_mix_gain_parameter_id},
                                   {"default_output_mix_gain_db", sub.default_output_mix_gain_db},
                                   {"layouts", std::move(layouts)}});
    }
    const auto reason = catalogue.refusal(p.id);
    return {{"type", "presentation"},
            {"presentation", p.id},
            {"annotations", labels(p.annotations)},
            {"sub_mixes", std::move(sub_mixes)},
            {"renderable", !reason},
            {"reason", reason ? value(reason->message) : value(nullptr)}};
}
void emit_catalogue(std::ostream &report, const Catalogue &catalogue) {
    const auto &d = catalogue.descriptors;
    object sequence{{"type", "sequence"}, {"primary_profile", d.primary_profile},
                    {"additional_profile", d.additional_profile}, {"descriptor_bytes", d.descriptor_bytes}};
    if (!catalogue.placement.mp4) sequence["descriptor_offset"] = catalogue.placement.offset;
    emit(report, std::move(sequence));
    for (const auto &c : d.codecs) emit(report, codec_row(c));
    for (const auto &e : d.elements) emit(report, element_row(e, d));
    for (const auto &p : d.presentations) emit(report, presentation_row(p, catalogue));
}
object parameter_row(const IamfParameter &p) {
    array subblocks;
    for (const auto &s : p.subblocks) {
        array values;
        for (std::uint32_t k = 0; k < s.count; ++k) {
            array object_values;
            for (const auto &v : s.values[k]) object_values.push_back(array{v.start, v.end});
            values.push_back(std::move(object_values));
        }
        subblocks.push_back(object{{"begin_sample", s.begin_sample},
                                   {"end_sample", s.end_sample},
                                   {"block_start_sample", s.block_start_sample},
                                   {"begin_tick", s.begin_tick},
                                   {"duration_ticks", s.duration_ticks},
                                   {"animation", name(s.animation)},
                                   {"values", std::move(values)}});
    }
    return {{"id", p.id},
            {"rate", p.rate},
            {"parameter_type", name(p.type)},
            {"defaulted", p.defaulted},
            {"subblocks", std::move(subblocks)}};
}
object unit_row(const IamfFrame &f) {
    array elements, gains;
    for (const auto &e : f.elements) {
        array signals;
        for (const auto &plane : e.planes) signals.push_back(static_cast<std::uint64_t>(plane.id));
        elements.push_back(object{{"element_id", e.element_id},
                                  {"signal_ids", std::move(signals)},
                                  {"mix_gain", parameter_row(e.mix_gain)},
                                  {"position", e.position ? value(parameter_row(*e.position)) : value(nullptr)}});
    }
    for (const auto &g : f.output_mix_gains) gains.push_back(parameter_row(g));
    return {{"type", "unit"},
            {"unit", f.unit},
            {"source_byte_offset", f.source_byte_offset},
            {"start_sample", f.info.start_sample},
            {"sample_count", f.info.sample_count},
            {"codec_valid", object{{"begin", optional(f.info.codec_valid.begin)}, {"end", optional(f.info.codec_valid.end)}}},
            {"elements", std::move(elements)},
            {"output_mix_gains", std::move(gains)},
            {"binding", f.scene ? value("bound") : value(f.binding_error ? f.binding_error->message : "unbound")}};
}
object speaker_row(const OarChannel &channel) {
    if (!channel.speaker) return {{"role", nullptr}, {"name", channel.name}, {"custom_id", 0}, {"polar", nullptr}};
    ooa_speaker s{};
    s.struct_size = sizeof s;
    s.role = static_cast<uint32_t>(channel.speaker->role);
    s.custom_id = channel.speaker->custom_id;
    s.position_known = channel.speaker->position.has_value();
    if (channel.speaker->position) {
        s.azimuth = channel.speaker->position->azimuth;
        s.elevation = channel.speaker->position->elevation;
        s.distance = channel.speaker->position->distance;
    }
    auto row = speaker(s).as_object();
    row["label"] = channel.name;
    return row;
}

// Render once in media order, preserving the filter history across cuts.
// Default output includes the response after the last valid sample. Movie
// edits place the rendered samples directly at their WAVE destinations.
class Render {
    using Planes = std::vector<std::vector<float>>;
    enum class End { none, renderer, output };

  public:
    Render(const IamfRequest &r, Input &source, Outputs &outputs, std::ostream &report)
        : request_(r), source_(source), outputs_(outputs), report_(report) {}

    void end_sequence(bool rebuild) {
        write_frame(*pending_, rebuild ? End::renderer : End::none);
        pending_.reset();
        if (rebuild) renderer_.reset();
    }
    void configure(const IamfFrame &first, const IamfReader &reader, object row) {
        const auto &elements = reader.elements();
        if (pending_) {
            const auto &previous = pending_->info;
            if (previous.sample_rate != first.info.sample_rate)
                fail({IamfStage::element, IamfStatus::unsupported, first.source_byte_offset, {}, 0,
                      "sample entry " + std::to_string(source_.entry()) + " changes the WAVE sample rate"}, "render");
            // Only a valid first sample can continue the old filter. Even
            // an entirely trimmed TU may carry its own output gain.
            const bool joined = previous.codec_valid.end.value_or(previous.sample_count) == previous.sample_count &&
                                first.info.codec_valid.begin.value_or(0) == 0 &&
                                first.info.codec_valid.end.value_or(first.info.sample_count) > 0;
            end_sequence(!same_elements(elements_, elements) || (renderer_->tail_samples() && !joined));
        }
        if (!renderer_) {
            create(first, elements);
            elements_ = elements;
            rendered_valid_ = false;
        }
        row["tail_samples"] = renderer_->tail_samples();
        row["position_update_samples"] = renderer_->position_update_samples();
        emit(report_, std::move(row));
        if (!wave_) open(first, *reader.mix_presentation_id());
    }
    void frame(IamfFrame &&f, object container) {
        if (pending_) write_frame(*pending_, End::none);
        pending_ = std::move(f);
        pending_container_ = std::move(container);
    }
    void finish() {
        if (!pending_) throw std::runtime_error("input produced no frames");
        write_frame(*pending_, End::output);
        pending_.reset();
        if (edits_ && edits_->finish() != wave_->samples()) throw std::runtime_error("incomplete IAMF movie timeline");
        wave_->close();
        object end{{"type", "segment_end"}, {"file", segment_.filename().string()}, {"samples", wave_->samples()}};
        end["exported_tail_samples"] = request_.movie || carry_.empty() ? 0 : carry_.front().size();
        if (request_.movie) end["silence_samples"] = silence_;
        emit(report_, std::move(end));
    }
    std::uint64_t exported() const { return static_cast<std::uint64_t>(wave_->samples()); }

  private:
    void create(const IamfFrame &f, const std::vector<IamfElementInfo> &elements) {
        OarDiagnostic d;
        renderer_ = OarRenderer::create({targets.at(request_.target).output, f.info.sample_rate, f.info.sample_count, 0},
                                        elements, d, request_.binaural_filters);
        if (!renderer_) {
            emit(std::cerr, {{"type", "diagnostic"}, {"operation", "renderer_create"}, {"format", "iamf"},
                             {"element_id", optional(d.element_id)}, {"oar_error", d.oar_error}, {"message", d.message}});
            throw std::runtime_error("renderer_create: " + d.message);
        }
    }
    void open(const IamfFrame &f, std::uint32_t presentation) {
        array speakers;
        std::vector<uint32_t> roles;
        for (const auto &c : renderer_->channels()) {
            speakers.push_back(speaker_row(c));
            if (c.speaker) roles.push_back(static_cast<uint32_t>(c.speaker->role));
        }
        const auto mask = roles.size() == renderer_->channels().size() ? ordered_mask(roles) : 0;
        segment_ = request_.output;
        wave_ = std::make_unique<WaveFile>(outputs_.stage(segment_), static_cast<int>(f.info.sample_rate),
                                           static_cast<int>(renderer_->channels().size()), mask);
        if (request_.movie && !source_.track()->edits.empty()) {
            auto plan = source_.movie_timeline(f.info.sample_rate, f.info.sample_count, presentation);
            plan.visit([](int64_t, mp4::Window) {}, [&](int64_t at, int64_t length) {
                wave_->position(at);
                wave_->silence(length);
                silence_ += length;
            });
            edits_.emplace(std::move(plan));
        }
        emit(report_, {{"type", "segment"},
                       {"config", 1},
                       {"file", segment_.filename().string()},
                       {"channels", renderer_->channels().size()},
                       {"rate", f.info.sample_rate},
                       {"wave_mask", renderer_->channels().size() > 2 ? mask : 0},
                       {"speakers", std::move(speakers)},
                       {"signal_ids", nullptr},
                       {"target", request_.target},
                       {"delay_samples", renderer_->delay_samples()},
                       {"tail_samples", renderer_->tail_samples()},
                       {"position_update_samples", renderer_->position_update_samples()},
                       {"binaural_filters", request_.binaural_filters.empty() ? value(nullptr) : value(request_.binaural_filters)}});
    }
    void write(const Planes &planes, std::int64_t source, std::uint32_t offset,
               std::uint32_t count, array &slices) {
        if (!count && !edits_) return;
        std::vector<Plane> view;
        for (const auto &p : planes) view.push_back({p.data(), 1});
        auto place = [&](int64_t at, uint32_t from, uint32_t length) {
            slices.push_back(object{{"source_sample", source + from}, {"output_sample", at}, {"samples", length}});
            wave_->append(view, from, length);
        };
        if (edits_) {
            // Advance over the complete media interval, including decoder
            // priming. An explicit edit may only select valid samples.
            edits_->write(offset + count, [&](int64_t at, int64_t from, int64_t length) {
                if (from < offset) throw std::runtime_error("IAMF movie edit selects codec pre-skip");
                wave_->position(at);
                place(at, static_cast<uint32_t>(from), static_cast<uint32_t>(length));
            });
        } else {
            place(wave_->samples(), offset, count);
        }
    }
    // Consume previous renderers' responses once, in valid sample order.
    // Movie edits can then address any rendered sample any number of times.
    std::uint32_t overlap(Planes &out, std::uint32_t begin, std::uint32_t count) {
        if (carry_.empty()) return 0;
        const auto left = static_cast<std::uint32_t>(carry_.front().size()) - consumed_;
        const auto used = std::min(left, count);
        for (std::size_t c = 0; c < out.size(); ++c)
            for (std::uint32_t i = 0; i < used; ++i) out[c][begin + i] += carry_[c][consumed_ + i];
        consumed_ += used;
        if (used == left) {
            carry_.clear();
            consumed_ = 0;
        }
        return used;
    }
    // A response begins inside the final TU at the first trimmed sample,
    // then continues in the drained blocks. Even across short runs, only
    // one summed response of at most the longest filter tail is retained.
    void keep_tail(const Planes &out, std::uint32_t end, std::uint32_t tail) {
        if (!tail && carry_.empty()) return;
        Planes drained;
        const auto padding = static_cast<std::uint32_t>(out.front().size()) - end;
        if (tail > padding && renderer_->drain(drained) != OarStatus::ok) render_failure("renderer_drain");
        carry_.resize(out.size());
        for (std::size_t c = 0; c < out.size(); ++c) {
            auto &p = carry_[c];
            p.erase(p.begin(), p.begin() + consumed_);
            p.resize(std::max<std::size_t>(p.size(), tail));
            for (std::uint32_t i = 0; i < tail; ++i)
                p[i] += i < padding ? out[c][end + i] : drained[c][i - padding];
        }
        consumed_ = 0;
    }
    void write_frame(const IamfFrame &f, End finish) {
        Planes out;
        if (renderer_->render(f, out) != OarStatus::ok) render_failure("renderer_render");
        const auto n = f.info.sample_count;
        const auto begin = f.info.codec_valid.begin.value_or(0), end = f.info.codec_valid.end.value_or(n);
        const auto tail = renderer_->tail_samples();
        if (end > begin) rendered_valid_ = true;
        const auto used = overlap(out, begin, end - begin);
        const bool last = finish == End::output;
        auto row = unit_row(f);
        if (!pending_container_.empty()) row["container"] = std::move(pending_container_);
        array slices;
        write(out, f.info.start_sample, begin, end - begin, slices);
        if (finish == End::renderer || (last && !request_.movie)) {
            // An entire sequence can be codec priming. Only earlier
            // responses can remain in that case.
            keep_tail(out, end, rendered_valid_ ? tail : 0);
            if (last && !carry_.empty())
                write(carry_, f.info.start_sample + end, 0, static_cast<std::uint32_t>(carry_.front().size()), slices);
        }
        row["render"] = object{{"delay_samples", renderer_->delay_samples()}, {"tail_samples", tail},
                               {"overlap_samples", used}, {"last", last}};
        row["written"] = std::move(slices);
        emit(report_, std::move(row));
    }
    [[noreturn]] void render_failure(const char *operation) {
        const auto &d = renderer_->diagnostic();
        emit(std::cerr, {{"type", "diagnostic"}, {"operation", operation}, {"format", "iamf"},
                         {"element_id", optional(d.element_id)}, {"oar_error", d.oar_error}, {"message", d.message}});
        throw std::runtime_error(std::string(operation) + ": " + d.message);
    }

    const IamfRequest &request_;
    Input &source_;
    Outputs &outputs_;
    std::ostream &report_;
    std::unique_ptr<OarRenderer> renderer_;
    std::vector<IamfElementInfo> elements_;
    bool rendered_valid_{};
    Planes carry_;
    std::uint32_t consumed_{};
    std::unique_ptr<WaveFile> wave_;
    fs::path segment_;
    std::optional<IamfFrame> pending_;
    object pending_container_;
    std::optional<mp4::PcmEdits> edits_;
    std::int64_t silence_{};
};

std::uint32_t select(std::optional<std::uint32_t> presentation, const Catalogue &catalogue, bool inspect) {
    const char *operation = inspect ? "inspect" : "render";
    const auto &d = catalogue.descriptors;
    if (d.presentations.empty()) fail(catalogue.missing_presentation(), operation);
    // Without a choice, the first mix presentation in the stream.
    const auto id = presentation.value_or(d.presentations.front().id);
    if (auto reason = catalogue.refusal(id)) {
        // PCM and parameters remain available for a layout with no OAR input.
        if (inspect && reason->stage == IamfStage::binding) return id;
        if (reason->status == IamfStatus::not_found) {
            std::string available;
            for (const auto &p : d.presentations) available += (available.empty() ? "" : ", ") + std::to_string(p.id);
            reason->message += "; the stream has " + available;
        }
        fail(*reason, operation);
    }
    return id;
}
} // namespace

bool iamf_target(const std::string &target) { return targets.contains(target); }

bool iamf_mp4(const fs::path &input) {
    std::ifstream file(input, std::ios::binary);
    if (!file) return false;
    // An ISO base media file goes to the IAMF path when it has an 'iamf' sample entry, usable or not.
    const auto mp4 = read_mp4(file);
    return mp4.status == IamfMp4Status::ok || mp4.iamf_entry_seen;
}

namespace {
// A track row of an IA sequence's catalogue: supported when a mix presentation
// renders, otherwise the first presentation's reason.
object iamf_track_row(unsigned stream, const std::variant<Catalogue, IamfDiagnostic> &described, bool selected) {
    value sample_rate = nullptr, diagnostic = nullptr;
    bool supported = false;
    if (const auto *refused = std::get_if<IamfDiagnostic>(&described)) {
        diagnostic = diagnostic_row(*refused, "tracks");
    } else {
        const auto &catalogue = std::get<Catalogue>(described);
        const auto &d = catalogue.descriptors;
        supported = std::ranges::any_of(d.presentations, [&](const auto &p) { return !catalogue.refusal(p.id); });
        if (!d.codecs.empty()) sample_rate = optional(d.codecs.front().sample_rate);
        if (!supported && !d.presentations.empty())
            diagnostic = diagnostic_row(*catalogue.refusal(d.presentations.front().id), "tracks");
        else if (!supported)
            diagnostic = diagnostic_row(catalogue.missing_presentation(), "tracks");
    }
    return {{"type", "track"},          {"stream", stream},       {"media_type", "audio"},
            {"codec", "iamf"},          {"codec_supported", supported}, {"sample_rate", sample_rate},
            {"channels", nullptr},      {"title", nullptr},       {"language", nullptr},
            {"default", selected},      {"diagnostic", diagnostic}};
}

const char *media_type(const std::string &handler) {
    if (handler == "soun") return "audio";
    if (handler == "vide") return "video";
    if (handler == "text" || handler == "sbtl" || handler == "subt") return "subtitle";
    return "data";
}
} // namespace

std::vector<object> iamf_tracks(const fs::path &input) {
    if (is_iamf(input)) {
        return {iamf_track_row(0, Input(input, 0, "tracks").catalogue(), true)};
    }
    // Every track of an MP4 file, by its index in 'moov'; --stream selects the IAMF ones.
    std::ifstream file(input, std::ios::binary);
    if (!file) throw std::runtime_error("cannot open " + input.string());
    const auto mp4 = read_mp4(file);
    if (mp4.all_tracks.empty()) {
        emit(std::cerr, {{"type", "diagnostic"}, {"operation", "tracks"}, {"format", "iamf-mp4"},
                         {"status", name(mp4.status)}, {"byte_offset", mp4.error_offset}, {"message", mp4.message}});
        throw std::runtime_error("IAMF in MP4: " + mp4.message);
    }
    std::vector<object> rows;
    for (const auto &summary : mp4.all_tracks) {
        const auto track = std::ranges::find(mp4.tracks, summary.index, &IamfMp4Track::index);
        const bool selected = !mp4.tracks.empty() && mp4.tracks.front().index == summary.index;
        object row;
        if (track != mp4.tracks.end()) {
            const auto &entry = track->entries[initial_entry_index(*track)];
            row = iamf_track_row(summary.index, catalogue_of(entry.descriptors, true, placement_of(*track, entry)),
                                 selected);
        } else {
            value diagnostic = nullptr;
            if (summary.iamf)
                diagnostic = object{{"type", "diagnostic"}, {"operation", "tracks"}, {"format", "iamf-mp4"},
                                    {"status", name(summary.status)}, {"byte_offset", summary.error_offset},
                                    {"message", summary.message}};
            else
                diagnostic = object{{"type", "diagnostic"}, {"operation", "tracks"}, {"format", "iamf-mp4"},
                                    {"status", "unsupported"}, {"byte_offset", nullptr},
                                    {"message", "not an IAMF track; the IAMF path reads IAMF tracks only"}};
            row = {{"type", "track"},
                   {"stream", summary.index},
                   {"media_type", media_type(summary.handler)},
                   {"codec", summary.iamf               ? value("iamf")
                             : summary.sample_entries.empty() ? value(nullptr)
                                                              : value(summary.sample_entries.front())},
                   {"codec_supported", false},
                   {"sample_rate", nullptr},
                   {"channels", nullptr},
                   {"title", nullptr},
                   {"language", nullptr},
                   {"default", false},
                   {"diagnostic", std::move(diagnostic)}};
        }
        row["track_id"] = summary.track_id;
        rows.push_back(std::move(row));
    }
    return rows;
}

void iamf_presentations(const IamfRequest &request) {
    const auto catalogue = Input(request.input, request.stream, "programmes").catalogue();
    for (const auto &p : catalogue.descriptors.presentations) emit(std::cout, presentation_row(p, catalogue));
}



void iamf_consume(const IamfRequest &request) {
    const bool inspect = request.command == "inspect";
    const char *operation = inspect ? "inspect" : "render";
    Input source(request.input, request.stream, operation);
    const auto catalogue = source.catalogue();
    const auto id = select(request.presentation, catalogue, inspect);
    const auto *track = source.track();
    if (request.movie && !source.movie_timescale()) throw std::runtime_error("missing IAMF movie timescale");
    std::unique_ptr<Outputs> outputs;
    std::ofstream file;
    std::ostream *report = &std::cout;
    if (!request.output.empty()) {
        outputs = std::make_unique<Outputs>(request.output, request.overwrite);
        const fs::path path = inspect ? request.output : request.output + ".jsonl";
        if (fs::exists(path) && fs::equivalent(path, request.input)) throw std::runtime_error("output aliases input");
        if (!inspect && fs::exists(request.output) && fs::equivalent(request.output, request.input))
            throw std::runtime_error("output aliases input");
        file.exceptions(std::ios::badbit | std::ios::failbit);
        file.open(outputs->stage(path));
        report = &file;
    }
    emit(*report, {{"type", "input"},
                   {"format", track ? "iamf-mp4" : "iamf"},
                   {"stream", source.stream()},
                   {"presentation", id},
                   {"presentation_selected", request.presentation.has_value()},
                   {"intent", operation},
                   {"byte_coordinates", "file"},
                   {"export_extent", request.movie ? "movie_edits" : "valid_samples_then_renderer_tail"}});
    if (track) {
        array edits;
        for (const auto &e : track->edits)
            edits.push_back(object{{"segment_duration", e.segment_duration}, {"media_time", e.media_time}});
        emit(*report, {{"type", "container"},
                       {"container", "mp4"},
                       {"track_id", track->track_id},
                       {"timescale", track->timescale},
                       {"movie_timescale", source.movie_timescale()},
                       {"samples", track->samples.size()},
                       {"fragmented", track->fragmented},
                       {"edits", std::move(edits)},
                       {"roll_distance", optional(track->roll_distance)},
                       {"roll_samples", track->roll_samples},
                       {"roll_implied", track->roll_implied},
                       {"sample_entries", track->entries.size()},
                       {"descriptor_offset", track->descriptors_offset}});
    }
    emit_catalogue(*report, catalogue);

    // Each IA sequence has its own reader. Keep the selected presentation ID
    // across sequences, even when the presentation changes its elements.
    std::optional<IamfReader> reader;
    std::int64_t next_sample = 0;
    std::optional<Render> render;
    if (!inspect) render.emplace(request, source, *outputs, *report);
    bool configured = false;
    std::uint64_t units = 0, timeline_mismatches = 0, valid_samples = 0;
    std::optional<mp4::Window> valid;
    bool uninterrupted = true;
    std::uint32_t sample_rate = 0;
    auto take = [&] {
        while (auto f = reader->pop()) {
            const auto sequence_offset = f->source_byte_offset;
            f->source_byte_offset = source.file_offset(sequence_offset);
            const auto begin = f->info.codec_valid.begin.value_or(0);
            const auto end = f->info.codec_valid.end.value_or(f->info.sample_count);
            if (begin < end) {
                const mp4::Window span{f->info.start_sample + begin, f->info.start_sample + end};
                if (!valid) valid = span;
                else {
                    if (span.begin != valid->end) uninterrupted = false;
                    valid->end = span.end;
                }
                valid_samples += end - begin;
            }
            if (!track && sample_rate && sample_rate != f->info.sample_rate)
                fail({IamfStage::element, IamfStatus::unsupported, source.file_offset(0), {}, 0,
                      "IA sequence changes the sample rate"}, operation);
            sample_rate = f->info.sample_rate;
            // A sequence after this one starts where its valid samples end: samples trimmed at the
            // end take no time on the track (IAMF section 6.2.2).
            next_sample = f->info.start_sample + end;
            if (!configured) {
                array elements;
                for (const auto &e : reader->elements())
                    elements.push_back(object{{"element_id", e.id},
                                              {"element_type", name(e.type)},
                                              {"channels", e.channels},
                                              {"sample_rate", e.sample_rate},
                                              {"samples_per_frame", e.samples_per_frame},
                                              {"sub_mix", e.sub_mix},
                                              {"loudspeaker_layout", optional(e.loudspeaker_layout)},
                                              {"expanded_loudspeaker_layout", optional(e.expanded_loudspeaker_layout)},
                                              {"headphones_rendering_mode", e.headphones_rendering_mode},
                                              {"binaural_filter_profile", e.binaural_filter_profile},
                                              {"mix_gain_parameter_id", e.mix_gain_parameter_id},
                                              {"position_parameter_id", optional(e.position_parameter_id)},
                                              {"gain_offset_db", optional(e.gain_offset_db)}});
                object row{{"type", "configuration"},
                           {"presentation", *reader->mix_presentation_id()},
                           {"elements", std::move(elements)}};
                if (track) row["sample_entry"] = source.entry();
                if (render) render->configure(*f, *reader, std::move(row));
                else emit(*report, std::move(row));
                configured = true;
            }
            ++units;
            object container;
            if (track) {
                // Each sample is one temporal unit; its duration counts the samples up to the end trim
                // and its decode time is the unit's first sample (IAMF section 6.2.2).
                const auto i = source.sample_at(sequence_offset);
                const auto &s = track->samples.at(i);
                if (i != units - 1)
                    fail({IamfStage::obu, IamfStatus::invalid_data, f->source_byte_offset, {}, 0,
                          "IAMF temporal unit out of sequence in MP4 sample"}, operation);
                bool timed = true;
                if (request.movie || track->edits.size() == 1) {
                    // Check cumulative endpoints relative to the first tfdt.
                    // Per-AU rounding would accumulate error on a fractional clock.
                    const auto ticks = s.decode_time - track->samples.front().decode_time + s.duration;
                    const auto lo = time::rescale(next_sample, track->timescale, sample_rate, time::Round::down);
                    const auto hi = time::rescale(next_sample, track->timescale, sample_rate, time::Round::up);
                    const bool contiguous = !i || s.decode_time == track->samples[i - 1].decode_time +
                                                                       track->samples[i - 1].duration;
                    if (!contiguous || hi < 0 || ticks < std::uint64_t(lo) || ticks > std::uint64_t(hi)) {
                        if (request.movie)
                            throw std::runtime_error("IAMF sample timing diverges from movie at byte " + std::to_string(s.offset));
                        uninterrupted = false;
                    }
                }
                if (!request.movie) {
                    // A version-1 tfdt can occupy all 64 unsigned bits.
                    // Scale only the PCM position, requiring an exact tick.
                    const auto lo = time::rescale(f->info.start_sample, track->timescale, sample_rate, time::Round::down);
                    const auto hi = time::rescale(f->info.start_sample, track->timescale, sample_rate, time::Round::up);
                    timed = lo >= 0 && lo == hi && std::uint64_t(lo) == s.decode_time &&
                            std::uint64_t(end) * track->timescale == std::uint64_t(s.duration) * sample_rate;
                }
                timeline_mismatches += !timed;
                container = object{{"sample", i}, {"sample_entry", s.entry}, {"decode_time", s.decode_time},
                                   {"duration", s.duration}, {"consistent", timed}};
            }
            if (render) {
                render->frame(std::move(*f), std::move(container));
            } else {
                auto row = unit_row(*f);
                if (track) row["container"] = std::move(container);
                emit(*report, std::move(row));
            }
        }
    };
    while (source.next_sequence()) {
        if (!track && units) {
            // ID namespaces restart even when the descriptors are identical.
            // Finish the previous unit before reporting the new catalogue.
            if (render) render->end_sequence(true);
            const auto next = source.catalogue();
            select(id, next, inspect);
            emit_catalogue(*report, next);
        }
        const auto *target = inspect ? nullptr : &targets.at(request.target);
        reader.emplace(IamfReaderConfig{.mix_presentation_id = id, .epoch = 1, .start_sample = next_sample,
                                        .playback_sound_system = target ? target->sound_system : std::nullopt},
                       target && target->output == OarTarget::binaural ? IamfPlayback::headphones : IamfPlayback::speakers);
        configured = false;
        for (;;) {
            const auto chunk = source.read();
            if (chunk.empty()) break;
            const auto status = reader->push(chunk);
            if (status != IamfStatus::ok && status != IamfStatus::need_input) {
                auto d = reader->diagnostic();
                d.byte_offset = source.file_offset(d.byte_offset);
                fail(d, operation);
            }
            take();
            if (track && units < source.samples_read())
                fail({IamfStage::obu, IamfStatus::invalid_data, track->samples[units].offset, {}, 0,
                      "IAMF sample lacks a complete temporal unit for this presentation"}, operation);
        }
        const auto status = reader->finish();
        if (status != IamfStatus::ok && status != IamfStatus::end_of_stream) {
            auto d = reader->diagnostic();
            d.byte_offset = source.file_offset(d.byte_offset);
            fail(d, operation);
        }
        take();
        if (!track && !configured)
            fail({IamfStage::obu, IamfStatus::invalid_data, source.file_offset(0), {}, 0,
                  "IA sequence without a complete temporal unit"}, operation);
    }
    if (!units) throw std::runtime_error("input produced no frames");
    if (render) render->finish();
    object end_row{{"type", "end"}, {"units", units}, {"exported_samples", render ? render->exported() : 0}};
    if (track) {
        // A single cut must cover exactly the valid samples. An intervening
        // sequence's pre-skip can split them into disjoint media intervals.
        value edit = nullptr;
        if (track->edits.size() == 1 && track->edits[0].media_time >= 0 && sample_rate && source.movie_timescale()) {
            // Movie export has already checked timing and excluded pre-skip.
            if (request.movie) edit = render->exported() == valid_samples;
            else if (!valid || !uninterrupted) edit = false;
            else {
                try {
                    const mp4::PcmTimeline movie{*track, source.movie_timescale(), sample_rate, next_sample};
                    const auto &cut = movie.cuts.front().media;
                    edit = cut.begin == valid->begin && cut.end == valid->end;
                } catch (const std::runtime_error &) {
                    // Inspection and default export report invalid edits without applying them.
                    edit = false;
                }
            }
        }
        end_row["container"] = object{{"units", track->samples.size()},
                                      {"timeline_mismatches", timeline_mismatches},
                                      {"edit_consistent", edit}};
    }
    emit(*report, std::move(end_row));
    if (outputs) {
        file.close();
        outputs->publish();
    }
}

json::object iamf_capabilities() {
    array names;
    for (const auto &[target, _] : targets) names.push_back(value(target));
    array codecs;
    object rates;
    for (const auto &codec : iamf_decoded_codecs()) {
        codecs.push_back(value(codec));
        array list;
        for (const auto rate : iamf_decoded_sample_rates(codec)) list.push_back(rate);
        rates[codec] = std::move(list);
    }
    return {{"codecs", std::move(codecs)},
            {"sample_rates", std::move(rates)},
            {"targets", std::move(names)},
            {"max_sub_mixes", 2},
            {"renderer", "liboar"},
            {"selection", "--presentation ID (default: the first mix presentation)"}};
}
} // namespace cli
