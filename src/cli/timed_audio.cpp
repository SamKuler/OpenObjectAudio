// SPDX-License-Identifier: Apache-2.0
#include "truehd_container.hpp"
#include "media.hpp"
#include "mp4_edits.hpp"
#include <ooa/truehd_probe.hpp>

extern "C" {
#include <libavutil/intreadwrite.h>
}

#include <algorithm>
#include <array>
#include <bit>
#include <deque>
#include <fstream>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
bool truehd(const AVCodecParameters& codec) {
    return codec.codec_type == AVMEDIA_TYPE_AUDIO && codec.codec_id == AV_CODEC_ID_TRUEHD;
}

struct TrackClock {
    AVRational pcm;
    unsigned frames_per_au;
    std::string codec;
    // mlpa fragments use the PCM clock. Other tracks may express the same
    // AU in a different integral number of media ticks.
    unsigned fragment_ticks{frames_per_au};
    std::optional<cli::DtsSampleEntry> dts{};
};

TrackClock packet_clock(const AVStream& stream, cli::TimedAudioInput::AuClock clock, const char* codec) {
    const AVRational pcm{1, static_cast<int>(clock.rate)};
    if (stream.codecpar->sample_rate <= 0) throw std::runtime_error("invalid " + std::string(codec) + " track sample rate");
    // trun durations are uint32_t. fragment_index checks exact agreement
    // with the coded AU before using the duration for any fragment.
    const auto ticks = av_rescale_q(clock.frames, pcm, stream.time_base);
    return {pcm, clock.frames, codec, static_cast<unsigned>(ticks), clock.dts};
}

struct TruehdRate {
    unsigned frames_per_au;
    int rate_code;
};

TruehdRate truehd_rate(int rate) {
    for (int shift = 0; shift <= 2; ++shift) {
        if (rate == (48000 << shift)) return {40u << shift, shift};
        if (rate == (44100 << shift)) return {40u << shift, 8 + shift};
    }
    throw std::runtime_error("unsupported TrueHD track sample rate");
}

// Count nominal frames before the demuxer distributes Block padding across
// laces. The decoder emits only the valid prefix of a terminating AU.
std::int64_t truehd_samples(const AVPacket& packet, int rate, unsigned frames_per_au) {
    const auto clock = truehd_rate(rate);
    std::span<const std::uint8_t> bytes(packet.data, static_cast<std::size_t>(packet.size));
    std::int64_t count = 0;
    while (!bytes.empty()) {
        const auto length = bytes.size() < 2 ? 0u : 2u * (AV_RB16(bytes.data()) & 0xfffu);
        if (length < 8 || length > bytes.size())
            throw std::runtime_error("expected complete TrueHD AUs in each container packet");
        if (AV_RB32(bytes.data() + 4) == 0xf8726fba &&
            (length == 8 || (bytes[8] >> 4) != clock.rate_code))
            throw std::runtime_error("TrueHD major sync disagrees with track sample rate");
        count += frames_per_au;
        bytes = bytes.subspan(length);
    }
    return count;
}

// FFmpeg's MOV edit-list processing can omit whole AUs at either end and
// rewrite timestamps of discarded samples. Keep its full demuxed track and
// verify original edit and fragment boundaries against the demuxed packets.
struct Box {
    std::ifstream& input;
    std::int64_t begin, end;

    std::uint64_t field(unsigned offset, unsigned width) const {
        if (end - begin < offset + width) throw std::runtime_error("truncated MP4 field");
        std::uint8_t bytes[8];
        if (!input.seekg(begin + offset).read(reinterpret_cast<char*>(bytes), width))
            throw std::runtime_error("MP4 read error");
        if (width == 1) return bytes[0];
        if (width == 2) return AV_RB16(bytes);
        if (width == 3) return AV_RB24(bytes);
        return width == 4 ? AV_RB32(bytes) : AV_RB64(bytes);
    }

    std::optional<Box> next(const char (&kind)[5], bool immediate = false) {
        while (begin < end) {
            auto size = field(0, 4);
            const auto type = field(4, 4);
            const auto header = size == 1 ? 16u : 8u;
            if (size == 1) size = field(8, 8);
            const auto remaining = static_cast<std::uint64_t>(end - begin);
            if (!size && header == 8) size = remaining;
            if (size < header || size > remaining)
                throw std::runtime_error("invalid MP4 box size");
            const auto body = begin + header;
            begin += static_cast<std::int64_t>(size);
            if (type == AV_RB32(kind)) return Box{input, body, begin};
            if (immediate) break;
        }
        return {};
    }

    Box take(const char (&kind)[5]) {
        const auto child = next(kind, true);
        if (!child) throw std::runtime_error(std::string("expected fragmented MP4 box ") + kind);
        return *child;
    }

    bool starts_with(const char (&kind)[5]) const {
        return begin != end && field(4, 4) == AV_RB32(kind);
    }

    unsigned time_width(unsigned allowed_flags = 0x00ffffff) const {
        const auto header = field(0, 4);
        if (header & ~(0x01000000u | allowed_flags))
            throw std::runtime_error("unsupported MP4 time field version or flags");
        return header >> 24 ? 8 : 4;
    }
};

struct FragmentRun {
    std::int64_t next_byte, end;
    std::uint64_t remaining;
};

using cli::Window;
using cli::edit_window;

struct Timeline {
    // Media windows of the current pass, in output order and increasing.
    std::deque<Window> windows{{0, INT64_MAX}};
    // Later passes. Each starts before the previous window ends, so its
    // first sample must be decoded again from an earlier worker state.
    std::deque<std::deque<Window>> replays{};
    std::int64_t minimum_frames{};
    // Output frames of a leading empty edit, before the first media sample.
    std::int64_t silence{};
    std::optional<std::deque<FragmentRun>> fragment_runs{};
};

struct FragmentTrack {
    std::uint64_t description, duration, size; // trex defaults
    bool selected;
    struct Entry {
        std::uint64_t moof, traf, time;
    };
    std::vector<Entry> entries{};
    bool has_tfra{};
    std::optional<Box> references{};
    std::int64_t reference_offset{};
};
using FragmentTracks = std::map<std::uint64_t, FragmentTrack>;

FragmentTrack& fragment_track(FragmentTracks& tracks, const Box& box) {
    const auto found = tracks.find(box.field(4, 4));
    if (found == tracks.end()) throw std::runtime_error("unknown MP4 fragment track");
    return found->second;
}

struct RunDefaults {
    std::int64_t base;
    std::uint64_t duration, size;
    bool selected;
};

RunDefaults run_defaults(Box header, const FragmentTrack& track, std::int64_t moof, std::int64_t implicit) {
    const auto flags = header.field(0, 4);
    if (flags & ~0x02003bULL) throw std::runtime_error("unsupported MP4 track fragment flags");
    const auto base = flags & 1 ? header.field(8, 8) :
                      static_cast<std::uint64_t>(flags & 0x020000 ? moof : implicit);
    unsigned cursor = flags & 1 ? 16 : 8;
    const auto description = flags & 2 ? header.field(cursor, 4) : track.description;
    if (flags & 2) cursor += 4;
    const auto duration = flags & 8 ? header.field(cursor, 4) : track.duration;
    if (flags & 8) cursor += 4;
    const auto size = flags & 16 ? header.field(cursor, 4) : track.size;
    if (flags & 16) cursor += 4;
    if (flags & 32) cursor += 4;
    if (header.end - header.begin != cursor || base > INT64_MAX || (track.selected && description != 1))
        throw std::runtime_error("invalid MP4 track fragment header");
    return {static_cast<std::int64_t>(base), duration, size, track.selected};
}

// FFmpeg expands the sample table into packets for the selected track.
// Discarded tracks still occupy ranges of the shared mdat.
FragmentRun media_run(Box run, const RunDefaults& defaults, const Box& media,
                      std::int64_t previous_end, const TrackClock& audio) {
    const auto fields = run.field(0, 4);
    const auto count = run.field(4, 4);
    const auto offset = fields & 1 ? static_cast<std::int32_t>(run.field(8, 4)) : 0;
    const auto bytes = 4u * static_cast<unsigned>(std::popcount(fields & 0xf00));
    const auto prefix = 8u + (fields & 1 ? 4u : 0u) + (fields & 4 ? 4u : 0u);
    if (!count || (fields & ~0x01000f05ULL) || (previous_end && !(fields & 1)) ||
        offset < std::max(previous_end, media.begin) - defaults.base || offset >= media.end - defaults.base ||
        static_cast<std::uint64_t>(run.end - run.begin) != prefix + count * bytes)
        throw std::runtime_error("invalid MP4 fragment run");
    const auto begin = defaults.base + offset;
    if (defaults.selected && !(fields & 0x100) && defaults.duration != audio.fragment_ticks)
        throw std::runtime_error("invalid fragmented " + audio.codec + " sample duration");

    std::uint64_t length = count * defaults.size;
    const bool durations = fields & 0x100, sizes = fields & 0x200;
    if (sizes || (defaults.selected && durations)) {
        // Read the variable-size rows sequentially. One seek per sample would
        // make long 1200-AU/s tracks disproportionately expensive to open.
        if (sizes) length = 0;
        run.input.seekg(run.begin + prefix);
        std::uint8_t row[16];
        for (std::uint64_t i = 0; i < count; ++i) {
            if (!run.input.read(reinterpret_cast<char*>(row), bytes))
                throw std::runtime_error("truncated MP4 fragment run");
            if (defaults.selected && durations && AV_RB32(row) != audio.fragment_ticks)
                throw std::runtime_error("invalid fragmented " + audio.codec + " sample duration");
            if (sizes) {
                const auto size = AV_RB32(row + (durations ? 4 : 0));
                if (!size) throw std::runtime_error("empty MP4 fragment sample");
                length += size;
            }
        }
    }
    if (!length || length > static_cast<std::uint64_t>(media.end - begin))
        throw std::runtime_error("MP4 run outside fragment payload");
    return {begin, begin + static_cast<std::int64_t>(length), count};
}

// A local sidx or a file-wide sidx can both describe successive moof/mdat
// pairs. The first offset is relative to the end of this particular sidx.
void segment_index(Box index, FragmentTracks& tracks, std::uint64_t time, unsigned media_scale) {
    auto& track = fragment_track(tracks, index);
    const auto width = index.time_width(0);
    const auto scale = index.field(8, 4);
    const auto start = index.field(12, width);
    const auto offset = index.field(12 + width, width);
    const auto count = index.field(12 + 2 * width, 4);
    index.begin += 16 + 2 * width;
    if (track.references || !scale || !count || count > UINT16_MAX ||
        count * 12 != static_cast<std::uint64_t>(index.end - index.begin) ||
        offset > static_cast<std::uint64_t>(INT64_MAX - index.end) ||
        (track.selected && (scale != media_scale || start != time)))
        throw std::runtime_error("invalid MP4 segment index");
    // Sparse companion tracks may skip audio-only fragments. Their
    // navigation offsets do not describe the selected stream. Validate
    // all shared mdat extents independently from the actual trun tables.
    if (!track.selected) return;
    track.references.emplace(index);
    track.reference_offset = index.end + static_cast<std::int64_t>(offset);
}

void check_segment(FragmentTrack& track, std::int64_t moof, std::int64_t end,
                   std::uint64_t duration) {
    if (!track.references) return;
    auto& row = *track.references;
    const auto size = row.field(0, 4);
    if (moof != track.reference_offset || (size & 0x80000000) ||
        size != static_cast<std::uint64_t>(end - moof) || row.field(4, 4) != duration)
        throw std::runtime_error("MP4 segment index disagrees with media");
    track.reference_offset = end;
    row.begin += 12;
    if (row.begin == row.end) track.references.reset();
}

void random_access_index(Box data, FragmentTracks& tracks, const FragmentTrack& audio) {
    const auto size = static_cast<std::uint64_t>(data.end - data.begin);
    auto index = data.take("mfra");
    while (index.starts_with("tfra")) {
        auto table = index.take("tfra");
        auto& track = fragment_track(tracks, table);
        const auto width = table.time_width(0);
        const auto lengths = static_cast<unsigned>(table.field(8, 4));
        const auto traf = 1 + ((lengths >> 4) & 3);
        const auto trun = 1 + ((lengths >> 2) & 3);
        const auto sample = 1 + (lengths & 3);
        const auto stride = 2 * width + traf + trun + sample;
        const auto count = table.field(12, 4);
        if (track.has_tfra || lengths > 63 || count != track.entries.size() ||
            count * stride + 16 != static_cast<std::uint64_t>(table.end - table.begin))
            throw std::runtime_error("invalid MP4 fragment index table");
        track.has_tfra = true;
        table.begin += 16;
        for (const auto& entry : track.entries) {
            // FFmpeg writes traf number 1 even for later tracks in a shared
            // moof. Bind by tfra track ID, absolute moof offset and audio time.
            const auto number = table.field(2 * width, traf);
            if ((track.selected && table.field(0, width) != entry.time) ||
                table.field(width, width) != entry.moof || (number != 1 && number != entry.traf) ||
                table.field(2 * width + traf, trun) != 1 || table.field(2 * width + traf + trun, sample) != 1)
                throw std::runtime_error("MP4 fragment index disagrees with media");
            table.begin += stride;
        }
    }
    const auto footer = index.take("mfro");
    if (!audio.has_tfra || data.begin != data.end || index.begin != index.end ||
        footer.end - footer.begin != 8 || footer.field(0, 4) || footer.field(4, 4) != size)
        throw std::runtime_error("invalid MP4 fragment index footer");
}

std::deque<FragmentRun> fragment_index(Box data, Box extensions, const AVStream& stream,
                                       const std::set<std::uint64_t>& track_ids, const TrackClock& audio_clock) {
    const auto ticks = audio_clock.fragment_ticks;
    if (stream.time_base.num != 1 ||
        av_compare_ts(ticks, stream.time_base, audio_clock.frames_per_au, audio_clock.pcm) != 0)
        throw std::runtime_error("fragmented " + audio_clock.codec + " media clock cannot represent the AU duration exactly");
    FragmentTracks tracks;
    const auto selected = static_cast<unsigned>(stream.id);
    while (auto defaults = extensions.next("trex")) {
        const auto id = defaults->field(4, 4);
        FragmentTrack track{defaults->field(8, 4), defaults->field(12, 4),
                            defaults->field(16, 4), id == selected};
        if (!track_ids.contains(id) || defaults->end - defaults->begin != 24 ||
            defaults->field(0, 4) || !tracks.emplace(id, std::move(track)).second)
            throw std::runtime_error("invalid MP4 fragment track defaults");
    }
    const auto found = tracks.find(selected);
    if (found == tracks.end()) throw std::runtime_error("missing " + audio_clock.codec + " fragment defaults");
    const auto& audio = found->second;
    std::deque<FragmentRun> audio_runs;
    std::vector<FragmentRun> ranges;
    std::uint64_t time = 0, sequence = 1;
    while (data.begin != data.end && !data.starts_with("mfra")) {
        while (data.starts_with("sidx"))
            segment_index(data.take("sidx"), tracks, time, static_cast<unsigned>(stream.time_base.den));
        const auto start = data.begin;
        auto moof = data.take("moof");
        auto media = data.take("mdat");
        const auto head = moof.take("mfhd");
        if (head.end - head.begin != 8 || head.field(0, 4) || head.field(4, 4) != sequence++)
            throw std::runtime_error("discontinuous MP4 fragment sequence");
        ranges.clear();
        std::int64_t implicit = start;
        std::uint64_t number = 0;
        while (moof.begin != moof.end) {
            auto part = moof.take("traf");
            const auto header = part.take("tfhd");
            auto& track = fragment_track(tracks, header);
            const auto defaults = run_defaults(header, track, start, implicit);
            const auto clock = part.take("tfdt");
            const auto width = clock.time_width(0);
            if (clock.end - clock.begin != 4 + width) throw std::runtime_error("invalid MP4 fragment clock");
            const auto timestamp = clock.field(4, width);
            const auto offset = static_cast<std::uint64_t>(start);
            if (!track.entries.empty() && track.entries.back().moof == offset)
                throw std::runtime_error("duplicate track in MP4 fragment");
            track.entries.push_back({offset, ++number, timestamp});
            std::uint64_t count = 0;
            do {
                const auto run = media_run(part.take("trun"), defaults, media,
                                           count ? implicit : 0, audio_clock);
                implicit = run.end;
                count += run.remaining;
                ranges.push_back(run);
                if (track.selected) audio_runs.push_back(run);
            } while (part.begin != part.end);
            if (track.selected) {
                if (timestamp != time || count > (INT64_MAX - time) / ticks)
                    throw std::runtime_error("invalid MP4 fragment decode time or sample count");
                const auto duration = count * ticks;
                check_segment(track, start, media.end, duration);
                time += duration;
            }
        }
        // trun order follows each track's timeline. File order can interleave
        // several tracks, but each mdat byte must belong to exactly one run.
        std::ranges::sort(ranges, {}, &FragmentRun::next_byte);
        for (const auto& range : ranges) {
            if (range.next_byte != media.begin) throw std::runtime_error("gap or overlap in MP4 fragment payload");
            media.begin = range.end;
        }
        if (!number || media.begin != media.end) throw std::runtime_error("unclaimed MP4 fragment payload");
    }
    if (audio_runs.empty()) throw std::runtime_error("missing " + audio_clock.codec + " fragments");
    for (const auto& [id, track] : tracks)
        if (track.references) throw std::runtime_error("incomplete MP4 segment index");
    if (data.begin != data.end) random_access_index(data, tracks, audio);
    return audio_runs;
}

// TS 102 114 E.2.2.3. MOV exposes the nominal frame size but drops
// LBRDurationMod. Multi-asset ddts describes the first asset. Its PCM
// sample count and the selected presentation must span the same time.
void check_dts_clock(Box track, const TrackClock& clock) {
    const auto child = [](Box parent, const char (&name)[5]) {
        auto box = parent.next(name);
        if (!box) throw std::runtime_error(std::string("missing MP4 box ") + name);
        return *box;
    };
    const auto media = child(track, "mdia");
    const auto info = child(media, "minf");
    auto table = child(child(info, "stbl"), "stsd");
    if (table.field(4, 4) != 1) throw std::runtime_error("expected one DTS-HD sample description");
    table.begin += 8;
    const auto [asset_rate, construction, groups, multiple] =
        clock.dts.value_or(cli::DtsSampleEntry{static_cast<unsigned>(clock.pcm.den), 18, 0, false});
    const bool core = construction == 1 || construction == 2 || construction == 4;
    auto entry = multiple ? child(table, "dtsh") : core ? child(table, "dtsc") :
                 construction == 17 ? child(table, "dtsl") : construction == 18 ? child(table, "dtse") :
                 child(table, "dtsh");
    if (entry.end - entry.begin < 28) throw std::runtime_error("truncated DTS-HD sample entry");
    entry.begin += 28; // AudioSampleEntry
    const auto ddts = entry.next("ddts");
    if (!ddts && !multiple && construction == 18) return; // Legacy single-asset Express.
    if (!ddts) throw std::runtime_error("missing DTS-HD ddts");
    const auto rate = ddts->field(0, 4);
    if (rate != asset_rate)
        throw std::runtime_error("DTS-HD ddts rate disagrees with the first asset");
    // Tables E-5 and 7-10 share group bits. Channel count alone
    // cannot distinguish a 7.1 assignment from 5.1 plus heights.
    if (groups) {
        const auto layout = ddts->field(17, 2);
        if (layout && layout != groups)
            throw std::runtime_error("DTS-HD ddts speaker groups disagree with the coded DTS bed");
    }
    const auto flags = ddts->field(13, 1);
    const auto modifiers = ddts->field(19, 1);
    const auto nominal = 512u << (flags >> 6);
    const auto frames = modifiers & 0x40 ? nominal * 3 / 2 : nominal;
    // Table E-3. An in-asset Core has no separate Core substream size
    // or speaker layout in ddts. ChannelLayout describes the presentation.
    if (construction >= 19 && ((ddts->field(13, 4) >> 4) & 0xfffff) != (31u << 14))
        throw std::runtime_error("expected DTS-HD in-asset CoreLayout 31 and CoreSize 0");
    if (((flags >> 1) & 31) != construction || bool(modifiers & 0x80) != multiple ||
        (construction != 18 && (modifiers & 0x40)) ||
        std::uint64_t{frames} * clock.pcm.den != rate * clock.frames_per_au)
        throw std::runtime_error("DTS-HD ddts description disagrees with the coded access unit");
}

// media_time uses the track timescale, segment_duration the movie timescale.
// truehd_edits admits one leading media_time -1 edit, played as silence, and
// media edits that repeat or precede earlier ones. Each such edit starts a
// replay pass. Within an edit, samples always play forward at unit rate.
Timeline movie_timeline(const std::filesystem::path& path, const AVStream& stream, const TrackClock& audio_clock,
                        bool truehd_edits) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    Box data{file, 0, file.tellg()};
    auto movie = data.next("moov");
    if (!movie) throw std::runtime_error("missing MP4 movie");
    const auto header = Box(*movie).next("mvhd");
    if (!header) throw std::runtime_error("missing MP4 movie header");
    const auto clock = header->field(4 + 2 * header->time_width(), 4);
    if (!clock) throw std::runtime_error("invalid MP4 movie timescale");
    const auto extensions = Box(*movie).next("mvex");
    std::optional<Box> track;
    std::set<std::uint64_t> track_ids;
    while (auto candidate = movie->next("trak")) {
        const auto tkhd = Box(*candidate).next("tkhd");
        if (!tkhd) continue;
        const auto id = tkhd->field(4 + 2 * tkhd->time_width(), 4);
        if (extensions && (!id || !track_ids.insert(id).second))
            throw std::runtime_error("invalid fragmented MP4 track ID");
        if (id != static_cast<unsigned>(stream.id)) continue;
        if (track) throw std::runtime_error("ambiguous MP4 track ID");
        track.emplace(*candidate);
    }
    if (!track) throw std::runtime_error("missing MP4 track header");
    if (audio_clock.dts || stream.codecpar->codec_tag == MKTAG('d', 't', 's', 'e'))
        check_dts_clock(*track, audio_clock);
    Timeline timeline;
    if (extensions) timeline.fragment_runs = fragment_index(data, *extensions, stream, track_ids, audio_clock);
    auto edits = track->next("edts");
    if (!edits) return timeline;
    auto list = edits->next("elst");
    if (!list || edits->next("elst") || track->next("edts"))
        throw std::runtime_error("expected one MP4 edit list");
    const auto width = list->time_width(0);
    const auto count = list->field(4, 4);
    const auto stride = 2 * width + 4;
    if (!count || 8 + count * stride != static_cast<std::uint64_t>(list->end - list->begin))
        throw std::runtime_error("invalid MP4 edit list size");

    list->begin += 8;
    const auto media = stream.time_base;
    const auto empty = ~std::uint64_t{} >> (64 - 8 * width); // media_time -1
    std::uint64_t earliest_start = 0;
    // Movie ticks before the next edit, once a leading empty edit has
    // anchored the output to the movie clock.
    std::optional<std::uint64_t> elapsed;
    for (std::uint64_t i = 0; i < count; ++i, list->begin += stride) {
        const auto duration = list->field(0, width);
        const auto start = list->field(width, width);
        const auto speed = list->field(2 * width, 4);
        // delay_moov writes a zero-length placeholder before the first moof.
        if (extensions && count == 1 && !duration && !start && speed == 65536) return timeline;
        if (truehd_edits && i == 0 && count > 1 && start == empty && duration && duration <= INT64_MAX &&
            speed == 65536) {
            timeline.silence = av_rescale_rnd(static_cast<std::int64_t>(duration), audio_clock.pcm.den,
                                              static_cast<std::int64_t>(clock), AV_ROUND_UP);
            if (timeline.silence < 0) throw std::runtime_error("MP4 empty edit exceeds PCM sample clock");
            timeline.windows.clear();
            elapsed = duration;
            continue;
        }
        // A fragmented movie cannot state the length of media that follows
        // in later fragments. Its last edit may then run to the track end.
        const bool open = elapsed && extensions && i + 1 == count && !duration;
        if ((!duration && !open) || duration > INT64_MAX || (start >> (width * 8 - 1)) || speed != 65536)
            throw std::runtime_error("expected a positive-duration, unit-rate MP4 media edit");
        if (!truehd_edits && start < earliest_start)
            throw std::runtime_error("overlapping or out-of-order MP4 media edits");
        if (!truehd_edits && i + 1 < count) {
            // Starts are integral media ticks. Round the duration up on that
            // clock to detect overlaps smaller than one PCM sample.
            const auto ticks = av_rescale_rnd(static_cast<std::int64_t>(duration), media.den,
                                              static_cast<std::int64_t>(clock) * media.num, AV_ROUND_UP);
            if (ticks < 0) throw std::runtime_error("MP4 edit exceeds media clock");
            earliest_start = start + static_cast<std::uint64_t>(ticks);
        }
        Window window;
        // The track must reach the furthest edit, which need not be the last.
        std::int64_t minimum = 0;
        if (open) {
            const auto first = av_rescale_q_rnd(static_cast<std::int64_t>(start), media, audio_clock.pcm, AV_ROUND_UP);
            if (first < 0 || first == INT64_MAX) throw std::runtime_error("MP4 edit exceeds PCM sample clock");
            window = {first, INT64_MAX};
            minimum = first + 1;
        } else if (elapsed) {
            const auto placed = cli::movie_window(start, *elapsed, duration, media, clock, audio_clock.pcm);
            *elapsed += duration;
            window = placed.media;
            minimum = placed.minimum_frames;
        } else {
            window = edit_window(start, duration, media, clock, audio_clock.pcm, &minimum);
        }
        timeline.minimum_frames = std::max(timeline.minimum_frames, minimum);
        if (i == 0) timeline.windows.clear();
        if (window.begin < window.end) {
            // A window that starts before the previous one ends (a repeat,
            // an earlier edit, or movie rounding that gives an edit one more
            // frame than its media span) needs a second decode, not a cut.
            auto& pass = timeline.replays.empty() ? timeline.windows : timeline.replays.back();
            if (pass.empty() || window.begin >= pass.back().end) pass.push_back(window);
            else if (truehd_edits) timeline.replays.push_back({window});
            else throw std::runtime_error("overlapping or out-of-order MP4 media edits");
        }
    }
    if (timeline.windows.empty()) throw std::runtime_error("MP4 edits select no PCM samples");
    return timeline;
}

struct TruehdSegment {
    unsigned skip;
    std::optional<std::int64_t> pts{};
    std::uint16_t next_clock{};

    // A natural wrap can look like a new programme, even after losing whole
    // AUs. Compare the missing samples allowed by timestamp quantization
    // with the 16-bit clock. AU alignment repeats after one common period.
    bool possible_wrap(std::int64_t elapsed, std::int64_t samples, AVRational clock,
                       const TrackClock& audio) const {
        if (!next_clock) return true;
        const auto lo = av_rescale_q_rnd(elapsed - 1, clock, audio.pcm, AV_ROUND_UP);
        const auto hi = av_rescale_q_rnd(av_sat_add64(elapsed, 1), clock, audio.pcm, AV_ROUND_DOWN);
        if (lo < 0 || hi < 0) throw std::runtime_error("Matroska timestamp exceeds PCM clock");
        constexpr unsigned wrap = 1u << 16;
        const auto lower = static_cast<std::uint64_t>(lo - samples);
        const auto upper = static_cast<std::uint64_t>(hi - samples);
        const auto limit = std::min(upper, lower + std::lcm(wrap, audio.frames_per_au) - 1);
        const auto first = (lower + next_clock + wrap - 1) / wrap * wrap - next_clock;
        for (auto missing = first; missing <= limit; missing += wrap)
            if (missing % audio.frames_per_au == 0) return true;
        return false;
    }

    // A fresh probe requires a complete major sync and matching restart
    // clocks across every substream in the first AU of the Block.
    bool begin(const AVPacket& packet, bool first, unsigned rate) {
        ooa::TruehdProbe probe;
        const auto head = probe.push({packet.data, static_cast<std::size_t>(packet.size)});
        if (head.status != ooa::TruehdStatus::unit_ready || probe.presentations().sample_rate != rate ||
            (!first && (head.unit.output_sample ||
                std::ranges::any_of(head.unit.restart, [](const auto& r) { return r.previous_check != 0; }))))
            throw std::runtime_error("expected independent TrueHD restart at byte " +
                                     std::to_string(packet.pos));
        if (!first) {
            if (!skip) return false;
            --skip;
        }
        next_clock = static_cast<std::uint16_t>(head.unit.output_sample);
        if (!skip) pts = packet.pts;
        return true;
    }
};

bool probe_container(std::istream& input, const char* rewind_error) {
    const auto state = input.rdstate();
    const auto start = input.tellg();
    if (start < 0) {
        input.clear(state);
        return false;
    }
    std::array<std::uint8_t, 2048 + AVPROBE_PADDING_SIZE> bytes{};
    input.read(reinterpret_cast<char*>(bytes.data()), 2048);
    const int size = static_cast<int>(input.gcount());
    input.clear();
    if (!input.seekg(start)) throw std::runtime_error(rewind_error);
    AVProbeData probe{"", bytes.data(), size, nullptr};
    const auto* format = av_probe_input_format(&probe, 1);
    if (!format) return false;
    const std::string_view name(format->name);
    return name == "matroska,webm" || name.starts_with("mov,");
}
} // namespace

bool TruehdContainer::recognizes(std::istream& input) {
    return probe_container(input, "cannot rewind TrueHD input");
}

bool cli::TimedAudioInput::recognizes(std::istream& input) {
    return probe_container(input, "cannot rewind audio input");
}

struct cli::TimedAudioInput::State {
    cli::InputFile input;
    TrackClock audio_clock{};
    cli::Packet packet = cli::make_packet();
    Timeline timeline;
    std::optional<TruehdSegment> segment;
    bool ended{};
    std::int64_t position{}, packet_frames{};
    std::int64_t anchor_pts{AV_NOPTS_VALUE}, anchor_sample{};
    struct Run {
        std::int64_t frames;
        bool keep;
    };
    std::deque<Run> pending;
    // A plain MP4 track duration can end inside the last packet, which
    // then plays only up to this sample.
    std::int64_t audible_end{INT64_MAX};

    State(const std::filesystem::path& path, std::optional<unsigned> stream_index,
          PacketCodec codec, const ResolveClock& resolve)
        : input(path, stream_index, codec) {
        if (!input.mov() && !input.matroska()) throw std::runtime_error("expected Matroska or MP4");
        // Fragment durations use the clock of one AU, even if the
        // first demuxed packet in a regular file contains several AUs.
        const auto* first = input.peek_block_start();
        if (!first) throw std::runtime_error(std::string(codec.name) + " track has no packets");
        const auto& stream = input.stream();
        const auto clock = resolve({first->data, size_t(first->size)}, stream.codecpar->sample_rate);
        audio_clock = packet_clock(stream, clock, codec.name);
        open_timeline(path, false);
    }

    State(const char* path, std::optional<unsigned> stream_index, std::optional<unsigned> selection)
        : input(path, stream_index, {"TrueHD", truehd, truehd_samples, true}),
          audio_clock{{1, input.stream().codecpar->sample_rate},
                      truehd_rate(input.stream().codecpar->sample_rate).frames_per_au, "TrueHD"} {
        if (selection && !input.matroska()) throw std::runtime_error("TrueHD segments require Matroska");
        if (!input.matroska() && (!input.mov() || input.stream().codecpar->codec_tag != MKTAG('m', 'l', 'p', 'a')))
            throw std::runtime_error("expected Matroska A_TRUEHD or MP4 mlpa");
        if (selection) segment.emplace(*selection);
        open_timeline(path, true);
    }

    void open_timeline(const std::filesystem::path& path, bool truehd_edits) {
        const auto& stream = input.stream();
        const auto& codec = *stream.codecpar;
        if (input.mov()) {
            timeline = movie_timeline(path, stream, audio_clock, truehd_edits);
        } else {
            // CodecDelay is track-wide. Block DiscardPadding is independent.
            if (codec.initial_padding < 0) throw std::runtime_error("invalid Matroska CodecDelay");
            timeline.windows.front().begin = av_rescale(codec.initial_padding, audio_clock.pcm.den, codec.sample_rate);
        }
    }

    void append(std::int64_t count, bool keep) {
        if (!count) return;
        if (!pending.empty() && pending.back().keep == keep) pending.back().frames += count;
        else pending.push_back({count, keep});
    }

    bool check_block_clock(const AVPacket& block) {
        // A Block timestamp applies to the first lace. Two quantized
        // timestamps can differ by one tick from the coded sample interval.
        if (block.pts == AV_NOPTS_VALUE) {
            if (segment) throw std::runtime_error("missing Matroska Block timestamp");
            return true;
        }
        const bool first = anchor_pts == AV_NOPTS_VALUE;
        bool gap = false;
        if (!first) {
            const auto elapsed = av_sat_sub64(block.pts, anchor_pts);
            const auto clock = input.stream().time_base;
            const auto samples = position - anchor_sample;
            const auto pcm = audio_clock.pcm;
            gap = av_compare_ts(av_sat_sub64(elapsed, 1), clock, samples, pcm) > 0;
            if ((gap && (!segment || segment->possible_wrap(elapsed, samples, clock, audio_clock))) ||
                av_compare_ts(av_sat_add64(elapsed, 1), clock, samples, pcm) < 0)
                throw std::runtime_error("discontinuous Matroska " + audio_clock.codec + " timeline at byte " +
                                         std::to_string(block.pos));
        }
        if (segment && (first || gap) &&
            !segment->begin(block, first, static_cast<unsigned>(audio_clock.pcm.den)))
            return false;
        // Explicit segments run on their own coded clock. Check neighboring
        // Blocks for jumps, retaining the track-wide anchor for ordinary reads.
        if (first || segment) {
            anchor_pts = block.pts;
            anchor_sample = position;
        }
        return true;
    }

    void check_fragment(std::int64_t count) {
        auto& runs = *timeline.fragment_runs;
        if (runs.empty() || count != audio_clock.frames_per_au || packet->duration != audio_clock.fragment_ticks ||
            (packet->flags & AV_PKT_FLAG_DISCARD))
            throw std::runtime_error("expected one full " + audio_clock.codec + " AU per fragmented MP4 sample");
        auto& part = runs.front();
        if (packet->pos != part.next_byte || packet->size > part.end - part.next_byte)
            throw std::runtime_error("MP4 packet outside its fragment");
        part.next_byte += packet->size;
        if (!--part.remaining) {
            if (part.next_byte != part.end) throw std::runtime_error("incomplete MP4 fragment payload");
            runs.pop_front();
        }
    }

    void cuts(const cli::PacketSamples& samples) {
        const auto count = samples.count;
        const auto first = position + samples.block_leading;
        auto last = position + count - samples.block_trailing;
        if (input.mov()) {
            const auto& stream = input.stream();
            const auto clock = stream.time_base;
            const auto pcm = audio_clock.pcm;
            if (packet->pts != packet->dts ||
                packet->pts < av_rescale_q_rnd(position, pcm, clock, AV_ROUND_DOWN) ||
                packet->pts > av_rescale_q_rnd(position, pcm, clock, AV_ROUND_UP))
                throw std::runtime_error("discontinuous MP4 " + audio_clock.codec + " timeline");
            if (timeline.fragment_runs) {
                check_fragment(count);
            } else if (stream.duration > 0 &&
                       stream.duration < av_rescale_q_rnd(position + count, pcm, clock, AV_ROUND_DOWN)) {
                // Use absolute boundaries. A 10 kHz clock alternates 8- and
                // 9-tick durations for 40-sample AUs at 48 kHz. Replays of
                // these samples keep the same end.
                audible_end = av_rescale_q_rnd(stream.duration, clock, pcm, AV_ROUND_UP);
                last = std::min(last, audible_end);
            }
        }
        // One packet can cross several edit boundaries. Keep the hidden
        // portions queued too, so decoder and filter histories stay continuous.
        auto cursor = position;
        if (!(packet->flags & AV_PKT_FLAG_DISCARD)) cursor = cover(position, first, last);
        append(position + count - cursor, false);
    }

    // Queue [cursor, last) against the current pass. Samples outside
    // [first, last) stay hidden. Returns the end of the last kept run.
    std::int64_t cover(std::int64_t cursor, std::int64_t first, std::int64_t last) {
        auto& windows = timeline.windows;
        while (!windows.empty() && windows.front().begin < last) {
            const auto window = windows.front();
            const auto begin = std::max(first, window.begin);
            const auto end = std::min(last, window.end);
            if (begin < end) {
                append(begin - cursor, false);
                append(end - begin, true);
                cursor = end;
            }
            if (window.end > last) break;
            windows.pop_front();
        }
        return cursor;
    }

    // The current pass has queued and handed out its last kept sample.
    bool pass_done() const {
        return timeline.windows.empty() && std::ranges::none_of(pending, &Run::keep);
    }

    // Start the next pass, or the final hidden run when none is left. A
    // worker restored at media frame from has already decoded the
    // container through frontier. It emits delay frames that precede from
    // on the compensated clock, then the samples of [from, frontier).
    void replay(std::int64_t from, std::int64_t frontier, unsigned delay) {
        pending.clear();
        timeline.windows.clear();
        if (!timeline.replays.empty()) {
            timeline.windows = std::move(timeline.replays.front());
            timeline.replays.pop_front();
        }
        append(delay, false);
        const auto last = std::min(frontier, audible_end);
        const auto cursor = from < last ? cover(from, from, last) : from;
        append(frontier - cursor, false);
    }

    bool read_packet() {
        cli::PacketSamples samples;
        const auto* block = input.matroska() ? input.peek_block_start() : nullptr;
        const bool read = (!block || check_block_clock(*block)) &&
                          input.read(packet.get(), samples, !segment || !segment->skip,
                                     audio_clock.frames_per_au, audio_clock.pcm.den);
        if (!read) {
            if (timeline.fragment_runs && !timeline.fragment_runs->empty())
                throw std::runtime_error("missing MP4 fragment samples");
            if (position < timeline.minimum_frames)
                throw std::runtime_error("MP4 edit extends past the audio track");
            if (segment && !segment->pts) throw std::runtime_error("TrueHD segment not found");
            return false;
        }
        if (position > INT64_MAX - samples.count) throw std::runtime_error(audio_clock.codec + " sample clock overflow");
        if (segment) segment->next_clock = static_cast<std::uint16_t>(segment->next_clock + samples.count);
        // Advance the absolute track position through earlier segments for
        // CodecDelay. Only the selected segment contributes to the PCM queue.
        if (!segment || !segment->skip) cuts(samples);
        position += samples.count;
        packet_frames = samples.count;
        return true;
    }
};

TruehdContainer::TruehdContainer(const char* path, std::optional<unsigned> stream_index,
                                 std::optional<unsigned> segment)
    : TimedAudioInput(std::make_unique<State>(path, stream_index, segment)) {}

TruehdContainer::~TruehdContainer() = default;

std::optional<std::int64_t> TruehdContainer::segment_pts() const {
    return state_->segment ? state_->segment->pts : std::nullopt;
}

namespace cli {
TimedAudioInput::TimedAudioInput(const std::filesystem::path& path, std::optional<unsigned> stream_index,
                                 PacketCodec codec, const ResolveClock& resolve)
    : state_(std::make_unique<State>(path, stream_index, codec, resolve)) {}

TimedAudioInput::TimedAudioInput(std::unique_ptr<State> state) : state_(std::move(state)) {}

TimedAudioInput::~TimedAudioInput() = default;

unsigned TimedAudioInput::stream_index() const {
    return static_cast<unsigned>(state_->input.stream().index);
}

unsigned TimedAudioInput::sample_rate() const {
    return static_cast<unsigned>(state_->audio_clock.pcm.den);
}

unsigned TimedAudioInput::container_sample_rate() const {
    return static_cast<unsigned>(state_->input.stream().codecpar->sample_rate);
}

std::int64_t TimedAudioInput::leading_silence() const {
    return state_->timeline.silence;
}

unsigned TimedAudioInput::frames_per_au() const {
    return state_->audio_clock.frames_per_au;
}

bool TimedAudioInput::matroska() const {
    return state_->input.matroska();
}

std::pair<int, int> TimedAudioInput::time_base() const {
    const auto time_base = state_->input.stream().time_base;
    return {time_base.num, time_base.den};
}

std::int64_t TimedAudioInput::packet_position() const {
    return state_->packet->pos;
}

std::int64_t TimedAudioInput::packet_pts() const {
    return state_->packet->pts;
}

std::int64_t TimedAudioInput::packet_samples() const {
    return state_->packet_frames;
}

std::int64_t TimedAudioInput::media_position() const {
    return state_->position;
}

std::vector<std::int64_t> TimedAudioInput::replay_starts() const {
    std::vector<std::int64_t> starts;
    for (const auto& pass : state_->timeline.replays) starts.push_back(pass.front().begin);
    return starts;
}

bool TimedAudioInput::pass_done() const {
    return state_->pass_done();
}

void TimedAudioInput::replay(std::int64_t from, std::int64_t frontier, unsigned delay) {
    state_->replay(from, frontier, delay);
}

std::span<const std::uint8_t> TimedAudioInput::next() {
    auto& state = *state_;
    if (state.ended) return {};
    do {
        if (!state.read_packet()) {
            state.ended = true;
            return {};
        }
    } while (state.segment && state.segment->skip);
    return {state.packet->data, static_cast<std::size_t>(state.packet->size)};
}

AudioSlice TimedAudioInput::take(unsigned frames) {
    auto& pending = state_->pending;
    if (pending.empty()) throw std::runtime_error("PCM exceeds " + state_->audio_clock.codec + " container timeline");
    auto& run = pending.front();
    const auto count = static_cast<unsigned>(std::min<std::int64_t>(frames, run.frames));
    const auto keep = run.keep;
    run.frames -= count;
    if (!run.frames) pending.pop_front();
    return {count, keep};
}
} // namespace cli
