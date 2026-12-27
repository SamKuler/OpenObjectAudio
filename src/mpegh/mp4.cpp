// SPDX-License-Identifier: Apache-2.0
#include "mp4.hpp"
#include "fields.hpp"

namespace ooa::mpegh {
namespace {
using namespace mp4;

struct MpegHFormat : CodedAudio {
    using File = Mp4File;
    using Track = Mp4Track;
    static constexpr auto composition_error = "composition offsets in an MPEG-H track";

    static bool selected(const File& file) { return file.mpegh_entry_seen; }
    static bool select(File& file, Mp4Summary& summary, const std::vector<Box>& entries) {
        summary.mpegh = std::ranges::any_of(entries, [](const Box& b) {
            return b.type == code("mhm1") || b.type == code("mhm2") ||
                   b.type == code("mha1") || b.type == code("mha2");
        });
        file.mpegh_entry_seen |= summary.mpegh;
        return summary.mpegh;
    }

    static void configure(Track& track, const Mp4Summary& summary, const std::vector<Box>& info,
                          const std::vector<Box>& entries) {
        const auto& entry = entries.front();
        const bool raw = entry.type == code("mha1");
        if (!raw && entry.type != code("mhm1"))
            fail(Issue::unsupported, entry.offset, "expected single-stream MPEG-H, found " + fourcc(entry.type));
        const auto boxes = audio_boxes(summary, info, entries, "MPEG-H");
        if (const auto* multi = find(boxes, code("maeM")))
            fail(Issue::unsupported, multi->offset, "multi-stream MPEG-H signalling");
        // ISO/IEC 23008-3:2015/Amd.2 §§20.4–6. Only mha1 uses the box
        // as the decoder configuration for the samples that follow.
        if (raw) {
            auto header = entry.cursor();
            header.skip(16);
            if (header.uint(2)) invalid(entry.offset, "nonzero mha1 channel count");
            if (const auto* scene = find(boxes, code("maeI")))
                fail(Issue::unsupported, scene->offset, "external MPEG-H scene in mha1");
        }
        auto& config = track.entries.emplace_back();
        if (const auto* mhac = find(boxes, code("mhaC"))) {
            if (std::ranges::count(boxes, code("mhaC"), &Box::type) != 1)
                invalid(mhac->offset, "multiple mhaC boxes");
            auto c = mhac->cursor();
            if (c.uint(1) != 1) fail(Issue::unsupported, mhac->offset, "unsupported mhaC version");
            config.profile_level = static_cast<unsigned>(c.uint(1));
            config.reference_layout = static_cast<unsigned>(c.uint(1));
            const auto length = c.uint(2);
            if (length != c.remaining()) invalid(mhac->offset, "invalid mhaC configuration length");
            if (raw) {
                config.config_file_offset = c.offset();
                config.raw_config_bytes = c.remaining();
            }
        }
        if (raw && !config.raw_config_bytes) invalid(entry.offset, "missing mha1 configuration");
    }

    static void initial(Track& track, const std::vector<Box>& table, std::uint64_t) {
        apply_sync_samples(track, table);
        if (!track.samples.empty() && !track.samples.front().sync)
            invalid(track.samples.front().offset, "MPEG-H track must start with a sync sample");
    }

    void validate(const Track&, const Sample& sample) const {
        if (!sample.size) invalid(sample.offset, "empty MPEG-H sample");
        if (sample.size > Limits::max_box_bytes)
            fail(Issue::unsupported, sample.offset, "MPEG-H sample exceeds inspection limit");
        media_extent(media, sample, "MPEG-H");
    }

    static void finish(File& file) {
        if (selected(file) && !file.movie_timescale) invalid(0, "empty movie timescale");
    }
};
} // namespace

Mp4File read_mp4(std::uint64_t size, const ReadAt& read) {
    return mp4::read_index<MpegHFormat>(size, read, {});
}

Mp4Result SampleReader::read_sample(const Mp4Sample& sample, const ReadAt& read, std::uint64_t offset) {
    using Status = Mp4Result::Status;
    packets.clear();
    earcon_frames = {};
    bytes_.resize(sample.size);
    if (!read(sample.offset, bytes_)) return {Status::read_error, sample.offset, "cannot read mhm1 sample"};
    bool config{}, frame{}, trim_pending{};
    for (std::size_t at = 0; at < bytes_.size();) {
        const auto where = sample.offset + at;
        // Bound the event directory even for runs of two-byte fill packets.
        if (packets.size() == 4096)
            return {Status::unsupported, where, "too many MHAS packets in one sample"};
        const auto result = probe_mhas_packet(std::span(bytes_).subspan(at), true);
        if (result.status != MhasStatus::packet_ready)
            return {Status::invalid_data, where, std::string(result.error)};
        const auto& packet = result.packet;
        const bool earcon = MpeghEarcons::handles(packet);
        if (packet.label > 16 && !earcon && !application_packet(packet.type))
            return {Status::unsupported, where, "unsupported auxiliary MHAS packet in mhm1"};
        // ISO/IEC 23008-3, 20.6.1. Each sample closes exactly one frame.
        // A label-2049 cue has its own frame and trim sequence.
        if (!earcon) {
            if (trim_pending && packet.type != 2)
                return {Status::invalid_data, where, "mhm1 truncation must precede its audio frame"};
            trim_pending = packet.type == 17;
        }
        switch (packet.type) {
        case 1:
            if (!sample.sync || config || frame) return {Status::invalid_data, where, "misplaced mhm1 configuration"};
            config = true;
            break;
        case 2:
            if (frame) return {Status::invalid_data, where, "multiple frames in mhm1 sample"};
            // ISO/IEC 23008-3 §20.6.1. The movie and each fragment start
            // with a configuration. Once repeated it is required at every RAP.
            if ((!offset || sample.fragment_start) && !config)
                return {Status::invalid_data, where, "missing initial mhm1 configuration"};
            if (sample.sync && offset) {
                if (repeat_config_ && *repeat_config_ != config)
                    return {Status::invalid_data, where, "inconsistent mhm1 sync sample configurations"};
                repeat_config_ = config;
            }
            frame = true;
            break;
        case 3:
            if (packets.empty() || packets.back().packet.type != 1)
                return {Status::unsupported, where, "mhm1 scene must follow configuration"};
            break;
        case 9: case 10:
            return {Status::invalid_data, where, "MHAS packet CRC in mhm1"};
        case 17:
            if (frame && !earcon) return {Status::invalid_data, where, "mhm1 truncation after frame"};
            break;
        }
        auto event = stream_.push(packet, offset + at);
        if (!event.error.empty()) return {Status::invalid_data, where, std::string(event.error)};
        if (packet.type == 2 && sample.sync && !event.independent)
            return {Status::invalid_data, where, "dependent frame in mhm1 sync sample"};
        if (packet.type == 2 && sample.sync && !config && !event.preroll)
            return {Status::unsupported, where, "expected AudioPreRoll for mhm1 sync sample reusing configuration"};
        if (earcon || packet.type == 2) {
            auto side = earcons_.push(packet, where, extract_earcons_);
            if (!side.error.empty()) return {Status::invalid_data, where, std::string(side.error)};
            if (side.pcm) earcon_frames[frame] = std::move(side.pcm);
        }
        packets.push_back({offset + at, packet, std::move(event)});
        at += result.consumed_bytes;
    }
    if (!frame) return {Status::invalid_data, sample.offset, "missing frame in mhm1 sample"};
    // Only complete earcon frames may continue a sequence in another sample.
    if (const auto error = earcons_.finish_frame(); !error.empty())
        return {Status::invalid_data, sample.offset + sample.size, std::string(error)};
    return {};
}
} // namespace ooa::mpegh
