// SPDX-License-Identifier: Apache-2.0
#include "media.hpp"
#include "eac3_timeline.hpp"
#include "../container/matroska_audio.hpp"
#include "wave_stream.hpp"
#include <algorithm>
#include <array>
#include <utility>

namespace cli {
namespace fs = std::filesystem;
using ooa::container::Codec;

namespace {
struct RawTrack {
    Codec codec;
    ooa::Eac3SyncframeHeader first;
};
std::optional<RawTrack> raw_track(std::span<const uint8_t> bytes) {
    const auto first = ooa::parse_eac3_syncframe_header(bytes);
    if (first.error == ooa::Eac3Error::invalid_syncword) return {};
    if (first.error == ooa::Eac3Error::truncated_header) {
        if (bytes.size() < 2 || !((bytes[0] == 0x0b && bytes[1] == 0x77) ||
                                  (bytes[0] == 0x77 && bytes[1] == 0x0b))) return {};
        throw RawHeaderError(OOA_TRUNCATED, first.error, "truncated AC-3/E-AC-3 header at byte 0");
    }
    if (first.error != ooa::Eac3Error::none)
        throw RawHeaderError(first.error == ooa::Eac3Error::unsupported_bitstream_id ? OOA_UNSUPPORTED : OOA_CORRUPT,
                             first.error, "invalid AC-3/E-AC-3 header at byte 0");

    // An AC-3 core can open an E-AC-3 programme. The next header fits
    // in the probe even after the longest AC-3 syncframe (3840 bytes).
    if (first.header.stream_type != ooa::Eac3StreamType::ac3_core)
        return RawTrack{Codec::eac3, first.header};
    if (first.header.frame_bytes < bytes.size()) {
        const auto next = ooa::parse_eac3_syncframe_header(bytes.subspan(first.header.frame_bytes));
        if (next.error == ooa::Eac3Error::none &&
            (next.header.stream_type == ooa::Eac3StreamType::dependent || next.header.substream_id))
            return RawTrack{Codec::eac3, first.header};
    }
    return RawTrack{Codec::ac3, first.header};
}

} // namespace

const char *InputContext::name() const {
    switch (kind_) {
    case Kind::ac3: return "ac3";
    case Kind::eac3: return "eac3";
    case Kind::wav: return "wav";
    case Kind::mov: return "mov,mp4,m4a,3gp,3g2,mj2";
    case Kind::mkv: return "matroska,webm";
    }
    return nullptr;
}

InputContext open_input(const fs::path &path) {
    if (!fs::is_regular_file(path)) throw std::runtime_error("input must be a local regular file");
    InputContext input;
    input.source_ = std::make_unique<std::ifstream>(path, std::ios::binary | std::ios::ate);
    auto &file = *input.source_;
    const std::streamoff length = file.tellg();
    if (length < 0) throw std::runtime_error("cannot open audio input");
    // A leading MOV box size can also begin with an AC-3 syncword.
    auto &reader = input.reader_.emplace(file, static_cast<uint64_t>(length));
    using Kind = InputContext::Kind;
    if (reader.file) {
        input.kind_ = reader.file->movie_timescale ? Kind::mov : Kind::mkv;
        return input;
    }

    auto &directory = reader.file.emplace();
    directory.track_count = 1;
    auto &track = directory.tracks.emplace_back();
    if (const auto wave = wave_input(file)) {
        input.kind_ = Kind::wav;
        describe_wave(track, *wave);
        input.position_ = wave->offset;
        input.remaining_ = wave->size;
    } else {
        std::array<uint8_t, 4096> prefix;
        const auto count = std::min<std::streamoff>(length, prefix.size());
        if (!file.read(reinterpret_cast<char *>(prefix.data()), count))
            throw std::runtime_error("cannot read audio header");
        const auto raw = raw_track(std::span(prefix).first(static_cast<size_t>(count)));
        if (!raw)
            throw InputError(OOA_UNSUPPORTED, "open_input", {}, "cannot open input: unrecognized audio format");
        input.kind_ = raw->codec == Codec::ac3 ? Kind::ac3 : Kind::eac3;
        track.codec = raw->codec;
        track.sample_rate = track.timescale = raw->first.sample_rate_hz;
        track.channels = raw->first.channel_count();
        input.remaining_ = static_cast<uint64_t>(length);
    }
    if (!file.seekg(static_cast<std::streamoff>(input.position_)))
        throw std::runtime_error("cannot seek to audio payload");
    return input;
}

bool supported_audio(const ooa::container::AudioTrack &track) {
    return track.codec == Codec::ac3 || track.codec == Codec::eac3;
}

InputFile::InputFile(const fs::path &path, std::optional<unsigned> index)
    : InputFile(open_input(path), index) {}

InputFile::InputFile(InputContext input, std::optional<unsigned> index)
    : context_(std::move(input)),
      track_(std::move(context_.reader_->select(index, {Codec::ac3, Codec::eac3}, context_.matroska()))) {
    if (mov()) {
        try {
            movie_.emplace(eac3_timeline(track_, context_.file().movie_timescale));
        } catch (const std::runtime_error &e) {
            throw InputError(OOA_CORRUPT, "edits", {}, e.what());
        }
        // A single edit shifts the media clock. Replays retain the coded
        // packet time and expose each destination at PCM delivery.
        if (track_.edits.size() == 1) media_start_ = track_.edits.front().media_time;
    } else if (matroska()) {
        clock_.emplace(context_.file().timestamp_scale_ns, track_.codec_delay_ns);
    }
    context_.reader_->file.reset();
}

ooa::time::Base InputFile::time_base() const {
    return clock_ ? clock_->base() : ooa::time::Base{1, static_cast<int32_t>(track_.timescale)};
}

ooa_time InputFile::start() const {
    if (!mov()) return {};
    const auto ticks = track_.edits.empty() ? *track_.packets.front().pts : 0;
    return {ticks, {1, track_.timescale}, 1, 0};
}

ooa_time InputFile::duration() const {
    if (movie_) {
        const auto ticks = track_.edits.empty()
            ? static_cast<int64_t>(eac3_media_duration(track_))
            : ooa::time::rescale(movie_->frames, track_.timescale, track_.sample_rate, ooa::time::Round::nearest);
        if (ticks == INT64_MIN) throw std::runtime_error("MP4 duration exceeds media clock");
        return {ticks, {1, track_.timescale}, 1, 0};
    }
    if (!track_.media_duration) return {};
    return {static_cast<int64_t>(track_.media_duration), {1, track_.timescale}, 1, 0};
}

uint64_t InputFile::initial_padding() const {
    // Informational only. Actual trims use the coded rate and the edit plan.
    if (matroska()) {
        const auto samples = ooa::time::rescale(static_cast<int64_t>(track_.codec_delay_ns), track_.sample_rate,
                                                1'000'000'000, ooa::time::Round::nearest);
        return static_cast<uint64_t>(std::max<int64_t>(samples, 0));
    }
    if (media_start_ && !track_.initial_padding) return static_cast<uint64_t>(movie_window().begin);
    return track_.initial_padding;
}

const ooa::mp4::PcmTimeline *InputFile::placements() const {
    if (!movie_) return nullptr;
    const auto &first = movie_->cuts.front();
    if (movie_->cuts.size() == 1 && !first.destination && first.media.end - first.media.begin == movie_->frames)
        return nullptr;
    return &*movie_;
}

bool InputFile::read_demuxed(Packet &packet) {
    if (!mov() && !matroska()) {
        // Raw streams and WAVE data chunks are contiguous byte ranges.
        auto &input = context_;
        if (!input.remaining_) return false;
        const auto count = static_cast<uint32_t>(std::min<uint64_t>(input.remaining_, 4096));
        packet.info = {};
        packet.info.offset = input.position_;
        packet.info.size = count;
        packet.bytes.resize(count);
        auto &file = *input.source_;
        if (!file.read(reinterpret_cast<char *>(packet.bytes.data()), count)) {
            const auto offset = input.position_ + static_cast<uint64_t>(file.gcount());
            throw InputError(file.eof() ? OOA_TRUNCATED : OOA_IO_ERROR, "read", offset,
                             "short audio read at byte " + std::to_string(offset));
        }
        input.position_ += count;
        input.remaining_ -= count;
        return true;
    }
    if (packet_index_ == track_.packets.size()) {
        if (track_.status != ooa::container::Status::ok) throw ooa::container::ReadError(track_);
        return false;
    }
    packet.info = track_.packets[packet_index_];
    try {
        context_.reader_->packet(track_, packet.info, packet.bytes);
    } catch (const std::runtime_error &error) {
        throw InputError(context_.source_->eof() ? OOA_TRUNCATED : OOA_IO_ERROR,
                         "read", packet.info.offset, error.what());
    }
    if (clock_) {
        try {
            const auto time = clock_->lace_time(track_, packet_index_);
            packet.info.pts = time.pts;
            packet.info.duration = time.duration;
        } catch (const std::runtime_error &error) {
            throw InputError(OOA_CORRUPT, "demux", packet.info.block_offset, error.what());
        }
    } else *packet.info.pts -= media_start_;
    ++packet_index_;
    return true;
}

// Attribute each primary frame to the packet containing its syncword. A WAVE
// read may finish mid-frame, so retain that packet until the header and payload
// complete. Dependent frames share the primary's sample interval.
void InputFile::map_samples(std::span<const uint8_t> bytes) {
    while (!bytes.empty()) {
        const auto frame = framer_.push(bytes);
        if (frame.status == ooa::Eac3FramingStatus::error)
            throw InputError(OOA_CORRUPT, "framing", frame.byte_offset,
                             "invalid container syncframe at elementary byte " + std::to_string(frame.byte_offset));
        bytes = bytes.subspan(frame.consumed_bytes);
        if (frame.status == ooa::Eac3FramingStatus::need_input) break;
        const auto &header = frame.frame.header;
        if (header.stream_type != ooa::Eac3StreamType::dependent && header.substream_id == 0) {
            auto owner = std::ranges::upper_bound(pending_, frame.byte_offset, {}, &PendingPacket::end);
            const auto rate = static_cast<int>(header.sample_rate_hz);
            if (!owner->samples.first_primary) {
                owner->samples.first_primary = frame.byte_offset - owner->begin;
                owner->samples.rate = rate;
            } else if (owner->samples.rate != rate) {
                owner->samples.rate = -1;
            }
            owner->samples.count += header.sample_count();
        }
        framed_end_ = frame.byte_offset + frame.frame.bytes.size();
    }
}

bool InputFile::queue_packet() {
    Packet next;
    if (!read_demuxed(next)) {
        const auto end = framer_.finish();
        if (end.status == ooa::Eac3FramingStatus::error)
            throw InputError(OOA_TRUNCATED, "framing", end.byte_offset,
                             "truncated container syncframe at elementary byte " + std::to_string(end.byte_offset));
        return false;
    }
    const auto begin = packet_end_;
    packet_end_ += next.bytes.size();
    pending_.push_back({std::move(next), begin, packet_end_, {}});
    map_samples(pending_.back().packet.bytes);
    return true;
}

void InputFile::apply_block_padding(size_t laces) {
    const auto ns = pending_.front().packet.info.discard_padding_ns;
    const auto pos = pending_.front().packet.info.block_offset;
    int rate = 0;
    int64_t total = 0;
    for (size_t i = 0; i < laces; ++i) {
        const auto &lace = pending_[i].samples;
        if (!lace.count) continue;
        if (lace.rate < 0 || (rate && rate != lace.rate))
            throw InputError(OOA_UNSUPPORTED, "demux", pos, "Matroska DiscardPadding across a sample rate change");
        rate = lace.rate;
        total += lace.count;
    }
    if (!rate) throw InputError(OOA_CORRUPT, "demux", pos, "Matroska DiscardPadding without a primary frame");
    // Convert before taking the magnitude: every supported PCM rate is below 1 GHz.
    const auto trim = ooa::time::samples_from_ns(ns, rate);
    if (trim < -total || trim > total)
        throw InputError(OOA_CORRUPT, "demux", pos, "Matroska DiscardPadding exceeds Block sample count");
    int64_t offset = 0;
    for (size_t i = 0; i < laces; ++i) {
        auto &samples = pending_[i].samples;
        samples.block_leading = std::clamp(-trim - offset, int64_t{0}, samples.count);
        offset += samples.count;
        samples.block_trailing = std::clamp(trim - (total - offset), int64_t{0}, samples.count);
    }
}

bool InputFile::read(Packet &packet, PacketSamples &samples) {
    if (raw() || mov()) {
        if (!read_demuxed(packet)) return false;
        // The AC-3 family BMFF decoder validates the six-block AU contract.
        samples = {};
        if (mov()) samples = {6 * 256, 0, static_cast<int>(track_.sample_rate)};
        return true;
    }
    if (!ready_) {
        if (pending_.empty() && !queue_packet()) return false;
        const auto &first = pending_.front().packet.info;
        // Only a Block-wide crop needs all laces resident. Count the
        // reconstructed prefix once per lace before buffering the Block.
        size_t count = 1;
        if (first.discard_padding_ns) {
            count = first.lace_count;
            const auto start = packet_index_ - pending_.size();
            uint64_t bytes = count * track_.packet_prefix.size();
            for (const auto &part : std::span(track_.packets).subspan(start, count)) bytes += part.size;
            if (bytes > ooa::container::matroska::packet_byte_limit)
                throw InputError(OOA_LIMIT_EXCEEDED, "demux", first.block_offset, "padded Matroska Block exceeds 64 MiB");
        }
        // The index contains complete lace groups. A split syncframe can
        // end in a subsequent Block or WAVE read; the framer rejects short EOF.
        while (pending_.size() < count || pending_[count - 1].end > framed_end_) queue_packet();
        if (first.discard_padding_ns) apply_block_padding(count);
        ready_ = count;
    }
    auto &first = pending_.front();
    packet = std::move(first.packet);
    samples = first.samples;
    pending_.pop_front();
    --ready_;
    return true;
}
} // namespace cli
