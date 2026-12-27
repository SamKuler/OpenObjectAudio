// SPDX-License-Identifier: Apache-2.0
#include "truehd_container.hpp"
#include "truehd_timing.hpp"
#include "../truehd_sample_clock.hpp"
#include "matroska_timing.hpp"
#include "../container/matroska_audio.hpp"
#include "../container/mp4_index.hpp"
#include "../container/reader.hpp"

#include <array>
#include <fstream>

namespace {
using ooa::container::Codec;
using ooa::container::Reader;
using ooa::container::ReadError;
using ooa::container::Status;
using ooa::time::Base;
using ooa::time::Round;
using ooa::time::rescale;

std::uint64_t input_size(std::ifstream& input) {
    const std::streamoff size = input.tellg();
    if (size < 0) throw std::runtime_error("cannot open audio container");
    return static_cast<std::uint64_t>(size);
}
} // namespace

struct cli::TimedAudioInput::State : cli::timing::Playback {
    std::ifstream input;
    Reader reader;
    ooa::container::AudioTrack track;
    CountPacket count_dts;
    std::vector<Window> dts_edits;
    std::optional<MatroskaClock> mkv;
    Base clock{};
    std::int64_t media_ticks{};
    std::size_t next_packet{}, cursor{};
    std::vector<std::uint8_t> buffer;
    struct Lace { std::int64_t frames; std::size_t pending; };
    std::array<Lace, 256> laces{}; // Matroska stores count - 1 in one byte.
    timing::TruehdFramer framer;
    ooa::TruehdSampleClock truehd_clock;
    // Reassembly storage ends with the bytes of the next incomplete AU.
    std::vector<std::uint8_t> units;
    std::size_t carried{};
    // Forward cursor in the track's packet index for inspect.
    std::size_t source_packet{};
    std::uint64_t source_begin{};

    State(const std::filesystem::path& path, std::optional<unsigned> stream, std::optional<unsigned> selection,
          bool binaural_96k, const ResolveClock& resolve = {}, CountPacket count = {})
        : input(path, std::ios::binary | std::ios::ate), reader(input, input_size(input)),
          track(std::move(reader.select(stream, {resolve ? Codec::dts : Codec::truehd}))),
          count_dts(std::move(count)) {
        const auto tick_ns = reader.file->timestamp_scale_ns;
        const auto movie_clock = reader.file->movie_timescale;
        reader.file.reset();
        if (resolve) {
            // The selected DTS programme may have a different clock from
            // the first asset. Keep this packet for the first next().
            reader.packet(track, track.packets.front(), buffer);
            const auto au = resolve(buffer, track, !tick_ns);
            audio_clock = {{1, static_cast<int>(au.rate)}, au.frames, "DTS-HD"};
        } else {
            const auto rate = static_cast<int>(track.sample_rate);
            audio_clock = {{1, rate}, timing::truehd_rate(rate).frames_per_au, "TrueHD", binaural_96k && rate == 96000};
        }
        if (tick_ns) {
            mkv.emplace(tick_ns, track.codec_delay_ns);
            clock = mkv->base();
            const auto delay = static_cast<std::int64_t>(track.codec_delay_ns);
            timeline.windows.front().media.begin = audio_clock.output_frame(
                ooa::time::samples_from_ns(delay, audio_clock.pcm.den));
            if (selection) segment.emplace(*selection);
        } else {
            if (selection) throw std::runtime_error("TrueHD segments require Matroska");
            clock = {1, static_cast<int>(track.timescale)};
            if (!track.fragmented) {
                const auto& last = track.packets.back();
                const auto end = static_cast<std::uint64_t>(*last.pts) + last.duration;
                media_ticks = static_cast<std::int64_t>(track.media_duration ? std::min(track.media_duration, end) : end);
            }
            try {
                movie_edits(movie_clock);
            } catch (const std::runtime_error& e) {
                throw ReadError(Status::invalid_data, e.what());
            }
        }
    }

    void movie_edits(std::uint32_t movie_clock) {
        if (track.edits.empty()) return;
        // A single (0, 0) edit represents the full fragmented track.
        const auto& first = track.edits.front();
        if (track.edits.size() == 1 && !first.segment_duration && !first.media_time) return;
        const bool truehd = track.codec == Codec::truehd;
        timing::MovieEdits plan{timeline, clock, movie_clock, audio_clock, truehd};
        if (truehd && std::ranges::any_of(track.edits, [](auto& e) { return e.media_time == -1; }))
            plan.elapsed = 0;
        timeline.windows.clear();
        for (const auto& edit : track.edits) {
            const bool open = !edit.segment_duration;
            const bool silent = edit.media_time == -1;
            if ((open || silent) && !plan.elapsed)
                throw std::runtime_error("expected a positive-duration MP4 media edit");
            const auto origin = *track.packets.front().pts;
            if (!silent && edit.media_time < origin)
                throw std::runtime_error("MP4 edit precedes the first media sample");
            const auto start = silent ? 0u : static_cast<std::uint64_t>(edit.media_time - origin);
            plan.add(start, edit.segment_duration, silent, open);
        }
        auto& windows = timeline.windows;
        // A one-sample edit on an odd 96 kHz instant can disappear while
        // the movie still has empty edits with a positive output length.
        if (!plan.source_selected || (windows.empty() && !timeline.silence))
            throw std::runtime_error("MP4 edits select no PCM samples");
        const auto backwards = [](const auto& a, const auto& b) { return a.media.end > b.media.begin; };
        if (truehd || std::ranges::adjacent_find(windows, backwards) == windows.end()) return;

        // DTS decodes each AU once. Keep all destinations in movie order,
        // and expose their union in media order to the XLL preroll probe.
        dts_edits.reserve(windows.size());
        for (const auto& run : windows) dts_edits.push_back(run.media);
        std::ranges::sort(windows, {}, [](const auto& run) { return run.media.begin; });
    }

    // Reordered WAVE writes need the clipped length of every edit up front.
    // Fragments and fixed-duration QuickTime packets each carry one full AU.
    // Packed AUs and terminating Core frames can have variable durations.
    std::int64_t dts_media_end() {
        const auto pcm = audio_clock.pcm;
        if (!track.fragmented) {
            // Rounding a coded endpoint up by less than one media tick can
            // affect only edits reaching that tick.
            const auto before = rescale(media_ticks - 1, clock, pcm, Round::up);
            if (clock.den % pcm.den == 0 ||
                std::ranges::all_of(dts_edits, [before](auto edit) { return edit.end <= before; }))
                return rescale(media_ticks, clock, pcm, Round::up);
        }
        const auto frames = audio_clock.frames_per_au;
        std::int64_t coded{};
        if (track.fragmented || track.quicktime_frames_per_packet.value_or(0)) {
            coded = static_cast<std::int64_t>(track.packets.size()) * frames;
        } else {
            // A fractional media tick can straddle the last PCM sample.
            // Count coded headers with independent ExSS history, keeping
            // the first packet and the playback queue untouched.
            auto scan = count_dts;
            std::vector<std::uint8_t> bytes;
            const AuClock au{static_cast<unsigned>(pcm.den), frames};
            for (const auto& packet : track.packets) {
                reader.packet(track, packet, bytes);
                const auto n = scan(bytes, static_cast<std::int64_t>(packet.offset), au, track, false);
                if (n > INT64_MAX - coded)
                    throw ReadError(Status::unsupported, "DTS-HD sample clock overflow", packet.offset);
                coded += n;
            }
        }
        if (!track.fragmented) set_media_duration(media_ticks, clock, coded);
        return std::min(coded, audible_end);
    }

    void check_movie_sample(const ooa::container::Packet& packet, std::int64_t frames, std::int64_t end) {
        // The native index validates fragment extents and continuity.
        // Check actual AU counts and fractional endpoints on the PCM grid.
        const auto pcm = audio_clock.pcm;
        if (!count_dts) {
            const auto frames_per_au = audio_clock.frames_per_au;
            const auto scale = std::int64_t{clock.den} * frames_per_au;
            if (const auto* error = truehd_clock.advance(frames / frames_per_au,
                    static_cast<std::int64_t>(packet.duration), framer.pending_bytes() != 0,
                    pcm.den, scale, track.fragmented, next_packet + 1 == track.packets.size()))
                throw ReadError(Status::invalid_data, error, packet.offset);
            if (!track.fragmented) set_media_duration(media_ticks, clock, end);
            return;
        }
        if (track.fragmented) {
            if (frames != audio_clock.frames_per_au)
                throw ReadError(Status::invalid_data, "expected one full DTS-HD AU per fragmented MP4 sample",
                                packet.offset);
            // The index already checks the fixed clock declared in ddts.
            if (!track.decoder_config.empty() && track.sample_entry != "mp4a") return;
            const auto duration = static_cast<std::int64_t>(packet.duration);
            if (!rescale(audio_clock.frames_per_au, pcm, clock, Round::down) ||
                duration < rescale(frames, pcm, clock, Round::down) ||
                duration > rescale(frames, pcm, clock, Round::up))
                throw ReadError(Status::invalid_data, "invalid fragmented " + audio_clock.codec +
                                " sample duration", packet.offset);
        }
        const auto ticks = *packet.pts - *track.packets.front().pts + static_cast<std::int64_t>(packet.duration);
        const bool allow_short = !track.fragmented && next_packet + 1 == track.packets.size();
        if (ticks > rescale(end, pcm, clock, Round::up) ||
            (!allow_short && ticks < rescale(end, pcm, clock, Round::down)))
            throw ReadError(Status::invalid_data, "discontinuous MP4 " + audio_clock.codec + " timeline", packet.offset);
        if (!track.fragmented) set_media_duration(media_ticks, clock, end);
    }

    // At a programme boundary the first AU may extend beyond this Block.
    // Probe only that AU without moving the packet cursor, decoding later
    // AUs or consuming their padding. Normal delivery still maps every lace.
    ooa::TruehdResult read_restart(ooa::TruehdProbe& probe, const ooa::container::Packet& first,
                                   std::int64_t stamp) {
        auto head = probe.push(buffer);
        BlockAnchor restart{stamp};
        std::vector<std::uint8_t> suffix;
        auto i = next_packet + first.lace_count;
        while (head.status == ooa::TruehdStatus::need_input && i < track.packets.size()) {
            auto packet = track.packets[i++];
            if (!packet.lace_index) {
                const auto pts = mkv->pts(*packet.pts);
                block_gap(restart, static_cast<std::int64_t>(packet.block_offset), pts,
                          audio_clock.frames_per_au, clock, false);
                restart.continuation = pts;
            }
            // A 12-bit length counts 16-bit words. Avoid copying a whole
            // packed audio packet to finish the probe.
            packet.size = std::min(packet.size, 2u * 0xfffu);
            reader.packet(track, packet, suffix);
            head = probe.push(suffix);
        }
        return head;
    }

    // Count each lace in order. A TrueHD AU belongs to the lace that holds its
    // first byte. The whole Block contributes one timestamp and one PCM crop.
    bool read_block(const ooa::container::Packet& first) {
        const auto packets = std::span(track.packets).subspan(next_packet, first.lace_count);
        const auto pos = static_cast<std::int64_t>(mkv ? first.block_offset : first.offset);
        std::int64_t frames{};
        cursor = 0;
        for (const auto& packet : packets) {
            const auto begin = packet.lace_index ? buffer.size() : 0;
            const auto bytes = std::uint64_t{packet.size} + track.packet_prefix.size();
            if (begin && bytes > ooa::container::matroska::packet_byte_limit - begin)
                throw ReadError(Status::unsupported, audio_clock.codec + " Block exceeds 64 MiB", first.block_offset);
            if (next_packet || packet.lace_index || !count_dts)
                reader.packet(track, packet, buffer, packet.lace_index != 0);
        }
        const auto pts = mkv ? mkv->pts(*first.pts) : 0;
        if (mkv && !check_block_clock(pos, pts, clock, !framer.pending_bytes(),
                                      [&](auto& probe) { return read_restart(probe, first, pts); }))
            return false;
        const auto rate = audio_clock.pcm.den;
        const AuClock au{static_cast<unsigned>(rate), audio_clock.frames_per_au};
        auto rest = std::span(buffer);
        for (const auto& packet : packets) {
            const auto payload = rest.first(track.packet_prefix.size() + packet.size);
            rest = rest.subspan(payload.size());
            const auto count = count_dts ? count_dts(payload, pos, au, track, true)
                                         : framer.count(payload, rate, packet.offset);
            laces[packet.lace_index] = {count, framer.pending_bytes()};
            frames += count;
        }
        if (position > INT64_MAX - frames) throw ReadError(Status::unsupported, audio_clock.codec + " sample clock overflow", first.offset);
        const auto end = position + frames;
        if (!mkv) {
            check_movie_sample(first, frames, end);
        } else if (anchor.pts == INT64_MIN || (segment && frames)) {
            // Ordinary reads retain the track origin. Explicit segments
            // advance their anchor only when this Block starts an AU.
            anchor = {pts, position};
        } else if (segment) {
            anchor.continuation = pts;
        }
        if (segment) segment->next_clock = static_cast<std::uint16_t>(segment->next_clock + frames);
        if (!segment || !segment->skip) {
            const auto trim = ooa::time::samples_from_ns(first.discard_padding_ns, audio_clock.pcm.den);
            // A continuation-only Block owns no audio, even for padding
            // that would otherwise round to zero on the PCM grid.
            if ((!frames && first.discard_padding_ns) || trim < -frames || trim > frames)
                throw ReadError(Status::invalid_data, "Matroska DiscardPadding exceeds Block sample count", first.block_offset);
            const auto begin = audio_clock.output_frame(trim < 0 ? position - trim : position);
            const auto last = std::min(audio_clock.output_frame(trim > 0 ? end - trim : end), audible_end);
            append(audio_clock.output_frame(end) - cover(audio_clock.output_frame(position), begin, last), false);
        }
        return true;
    }

    std::span<const std::uint8_t> read_packet() {
        while (next_packet < track.packets.size()) {
            const auto& packet = track.packets[next_packet];
            if (!packet.lace_index && !read_block(packet)) break;
            ++next_packet;
            packet_frames = laces[packet.lace_index].frames;
            position += packet_frames;
            if (segment && segment->skip) {
                source_packet = next_packet;
                continue;
            }
            const auto bytes = track.packet_prefix.size() + packet.size;
            const auto payload = std::span(buffer).subspan(cursor, bytes);
            cursor += bytes;
            return payload;
        }
        ended = true;
        framer.finish();
        if (position < timeline.minimum_frames) throw ReadError(Status::invalid_data, "MP4 edit extends past the audio track");
        if (segment && !segment->pts) throw std::runtime_error("TrueHD segment not found");
        return {};
    }

    const ooa::container::Packet& current() const { return track.packets[next_packet - 1]; }
    std::int64_t packet_position(std::size_t i) const {
        const auto& p = track.packets[i];
        return static_cast<std::int64_t>(mkv ? p.block_offset : p.offset);
    }
    std::optional<std::int64_t> packet_pts(std::size_t i) const {
        return mkv ? mkv->lace_time(track, i).pts : track.packets[i].pts;
    }
};

TruehdContainer::TruehdContainer(const std::filesystem::path& path, std::optional<unsigned> stream,
                                 std::optional<unsigned> segment, bool binaural_96k)
    : TimedAudioInput(std::make_unique<State>(path, stream, segment, binaural_96k)) {}

TruehdContainer::~TruehdContainer() = default;

std::optional<std::int64_t> TruehdContainer::segment_pts() const {
    return state_->segment ? state_->segment->pts : std::nullopt;
}

bool TruehdContainer::next_segment() {
    auto& s = *state_;
    if (!s.segment || !s.ended || s.next_packet == s.track.packets.size()) return false;
    // check_block_clock verified the next restart before stopping. Discard
    // the old encoder padding but keep the track position for CodecDelay.
    s.pending.clear();
    s.source_packet = s.next_packet;
    s.source_begin = 0;
    s.anchor = {};
    s.segment.emplace(0);
    s.ended = false;
    return true;
}

std::span<const std::uint8_t> TruehdContainer::next(const PacketSink& sink) {
    auto& s = *state_;
    s.units.erase(s.units.begin(), s.units.end() - static_cast<std::ptrdiff_t>(s.carried));
    for (;;) {
        const auto packet = TimedAudioInput::next();
        if (packet.empty()) return {};
        if (sink) map_packet(sink);

        // Framing already established the exact tail at each lace. An
        // aligned packet goes directly to the worker without a second scan.
        s.carried = s.laces[s.current().lace_index].pending;
        if (s.units.empty()) {
            if (!s.carried) return packet;
            const auto tail = packet.last(s.carried);
            s.units.assign(tail.begin(), tail.end());
            if (packet.size() > s.carried) return packet.first(packet.size() - s.carried);
        } else {
            s.units.insert(s.units.end(), packet.begin(), packet.end());
            if (s.units.size() > s.carried) return std::span(s.units).first(s.units.size() - s.carried);
        }
    }
}

std::int64_t TruehdContainer::delivered_position() const {
    const auto& clock = state_->audio_clock;
    return media_position() - (state_->carried ? clock.output_frame(clock.frames_per_au) : 0);
}

std::optional<TruehdContainer::AuSource> TruehdContainer::source(std::uint64_t elementary) {
    auto& s = *state_;
    // Packets occupy half-open ranges in the reassembled byte stream.
    // Walk the existing index, including packets containing only a continuation.
    while (s.source_packet < s.next_packet) {
        const auto i = s.source_packet;
        const auto end = s.source_begin + s.track.packet_prefix.size() + s.track.packets[i].size;
        if (elementary < end)
            return AuSource{i, elementary - s.source_begin, s.packet_position(i), s.packet_pts(i)};
        s.source_begin = end;
        ++s.source_packet;
    }
    return {};
}

std::uint64_t TruehdContainer::leading_silence() const {
    const auto& plan = state_->timeline;
    return plan.windows.empty() ? plan.silence : plan.windows.front().silence_before;
}

std::uint64_t TruehdContainer::remaining_silence() const {
    return state_->timeline.silence - state_->silence_taken;
}

namespace cli {
std::pair<std::int64_t, std::int64_t> movie_metadata_range(std::ifstream& file, std::int64_t bytes) {
    const ooa::mp4::ReadAt read = [&](std::uint64_t offset, std::span<std::uint8_t> data) {
        return bool(file.seekg(static_cast<std::streamoff>(offset)).read(
            reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size())));
    };
    const auto size = static_cast<std::uint64_t>(bytes);
    try {
        for (std::uint64_t at = 0; at < size;) {
            const auto box = ooa::mp4::file_box(size, read, at, false);
            at = box.body_offset + box.size;
            if (box.type == ooa::mp4::code("moov"))
                return {static_cast<std::int64_t>(box.body_offset), static_cast<std::int64_t>(at)};
        }
    } catch (const ooa::mp4::Failure& error) {
        throw std::runtime_error(error.message);
    }
    throw std::runtime_error("missing MP4 movie");
}

bool TimedAudioInput::recognizes(std::istream& input) { return Reader::recognizes(input); }

TimedAudioInput::TimedAudioInput(const std::filesystem::path& path, std::optional<unsigned> stream,
                                 const ResolveClock& resolve, CountPacket count)
    : TimedAudioInput(std::make_unique<State>(path, stream, std::nullopt, false, resolve, std::move(count))) {}

TimedAudioInput::TimedAudioInput(std::unique_ptr<State> state) : state_(std::move(state)) {}
TimedAudioInput::~TimedAudioInput() = default;
unsigned TimedAudioInput::stream_index() const { return state_->track.index; }
unsigned TimedAudioInput::sample_rate() const { return static_cast<unsigned>(state_->audio_clock.pcm.den); }
unsigned TimedAudioInput::container_sample_rate() const { return state_->track.sample_rate; }
bool TimedAudioInput::matroska() const { return state_->mkv.has_value(); }
std::pair<int, int> TimedAudioInput::time_base() const { return {state_->clock.num, state_->clock.den}; }

std::int64_t TimedAudioInput::packet_position() const {
    return state_->packet_position(state_->next_packet - 1);
}

std::optional<std::int64_t> TimedAudioInput::packet_pts() const {
    return state_->packet_pts(state_->next_packet - 1);
}

void TimedAudioInput::map_packet(const PacketSink& sink) const {
    const auto& track = state_->track;
    const auto& packet = state_->current();
    if (!track.packet_prefix.empty()) sink(track.packet_prefix_offset, track.packet_prefix.size());
    if (packet.size) sink(packet.offset, packet.size);
}

std::int64_t TimedAudioInput::packet_samples() const { return state_->packet_frames; }
std::int64_t TimedAudioInput::media_position() const { return state_->audio_clock.output_frame(state_->position); }
bool TimedAudioInput::has_dts_placements() const { return !state_->dts_edits.empty(); }

std::optional<ooa::mp4::PcmTimeline> TimedAudioInput::dts_placements(
        std::int64_t preroll, std::optional<std::int64_t> decoded) const {
    if (!has_dts_placements()) return {};
    const auto end = decoded ? std::min(preroll + *decoded, state_->audible_end) : state_->dts_media_end();
    return ooa::mp4::PcmTimeline(state_->dts_edits, {preroll, end});
}

std::vector<std::int64_t> TimedAudioInput::replay_starts() const { return state_->replay_starts(); }
bool TimedAudioInput::pass_done() const { return state_->pass_done(); }

void TimedAudioInput::replay(std::int64_t from, std::int64_t frontier, unsigned delay) {
    state_->replay(from, frontier, delay);
}

std::span<const std::uint8_t> TimedAudioInput::next() {
    if (state_->ended) return {};
    return state_->read_packet();
}

AudioSlice TimedAudioInput::take(unsigned frames) { return state_->take(frames); }
} // namespace cli
