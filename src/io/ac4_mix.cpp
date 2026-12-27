// SPDX-License-Identifier: Apache-2.0
#include "ac4_mix.hpp"
#include "io_render.hpp"
#include "../ac4/movie.hpp"
#include "../ac4/pcm.hpp"

#include <algorithm>
#include <array>
#include <deque>
#include <fstream>
#include <stdexcept>
#include <string_view>

namespace ooa::io {
namespace {
using Mix = ac4::AssociatedMix;
using Bytes = std::span<const std::uint8_t>;

[[noreturn]] void decode_error(std::uint64_t offset, std::string_view message) {
    fail(message.starts_with("unsupported ") ? OOA_UNSUPPORTED : OOA_CORRUPT,
         "ac4_mix", std::string(message), offset);
}

void check_mp4(const ac4::Mp4Result& result) {
    using enum ac4::Mp4Result::Status;
    if (result.status == ok) return;
    const auto status = result.status == read_error ? OOA_IO_ERROR :
                        result.status == unsupported || result.status == not_mp4 ? OOA_UNSUPPORTED : OOA_CORRUPT;
    fail(status, "ac4_mp4", result.message, result.error_offset);
}

// Ask the sync-frame parser for the next prefix size. No read-ahead
// beyond the current AU, including extended sizes and AC41 CRCs.
void read_raw(std::ifstream& file, auto consume) {
    std::vector<std::uint8_t> data;
    std::uint64_t offset{};
    for (;;) {
        const auto info = inspect_ac4_frame(data);
        if (info.status == Ac4Status::error) decode_error(offset, info.error);
        if (info.status == Ac4Status::frame_ready) {
            consume(info, data, offset, nullptr);
            offset += data.size();
            data.clear();
            continue;
        }
        if (file.eof()) {
            if (!data.empty()) fail(OOA_TRUNCATED, "ac4_sync", "truncated AC-4 sync frame", offset);
            if (!offset) fail(OOA_TRUNCATED, "ac4_sync", "empty input", 0);
            return;
        }
        const auto start = data.size();
        data.resize(info.required_bytes);
        file.read(reinterpret_cast<char*>(data.data() + start), data.size() - start);
        if (file.bad() || (file.fail() && !file.eof()))
            fail(OOA_IO_ERROR, "ac4_sync", "read failed", offset + start);
        data.resize(start + file.gcount());
    }
}

void read_movie(std::ifstream& file, const Ac4MixOptions& options, const Ac4MixSink& sink, auto consume) {
    file.seekg(0, std::ios::end);
    const auto size = file.tellg();
    if (size < 0) fail(OOA_IO_ERROR, "ac4_mp4", "cannot determine input size");
    const ac4::ReadAt read = [&](std::uint64_t pos, std::span<std::uint8_t> bytes) {
        file.seekg(static_cast<std::streamoff>(pos));
        return bool(file.read(reinterpret_cast<char*>(bytes.data()), bytes.size()));
    };
    const auto movie = ac4::read_mp4(size, read);
    check_mp4(movie);
    const auto it = std::ranges::find(movie.tracks, *options.stream, &ac4::Mp4Track::index);
    if (it == movie.tracks.end()) {
        for (const auto& entry : movie.all_tracks)
            if (entry.index == *options.stream && entry.ac4) check_mp4(entry);
        fail(OOA_NOT_FOUND, "ac4_mp4", "expected a track of the selected audio format");
    }
    const auto& track = *it;
    if (track.samples.empty()) fail(OOA_TRUNCATED, "ac4_mp4", "empty audio track");
    const auto& config = track.entries.front();
    if (options.movie_time) {
        try {
            const auto available = ac4::movie_samples(track, read);
            if (!track.edits.empty())
                sink.timeline(mp4::PcmTimeline(track, movie.movie_timescale, config.sample_rate, available));
        } catch (const std::runtime_error& error) {
            fail(file.fail() ? OOA_IO_ERROR : OOA_CORRUPT, "ac4_timeline", error.what());
        }
    }
    auto next_time = track.samples.front().decode_time;
    std::vector<std::uint8_t> data;
    for (const auto& sample : track.samples) {
        Ac4Inspection info;
        check_mp4(ac4::read_sample(track, sample, read, data, info, true));
        if (sample.decode_time != next_time) decode_error(sample.offset, "discontinuous AC-4 decode time");
        next_time += sample.duration;
        consume(info, data, sample.offset, &config);
    }
}

Mix::Mode mode(std::uint32_t value) {
    switch (value) {
    case OOA_IO_MIX_MAIN: return Mix::Mode::main;
    case OOA_IO_MIX_ASSOCIATED: return Mix::Mode::associated;
    case OOA_IO_MIX_COMBINED: return Mix::Mode::combined;
    default: fail(OOA_INVALID_ARGUMENT, "ac4_mix", "unknown AC-4 mix mode");
    }
}

Ac4MixOptions configure(const ooa_io_ac4_mix_config& config) {
    Ac4MixOptions options;
    if (config.stream != OOA_IO_AUTO_STREAM) options.stream = config.stream;
    if (config.movie_time > 1 || (config.movie_time && (!options.stream || config.preroll)))
        fail(OOA_INVALID_ARGUMENT, "ac4_mix", "movie edits require an MP4 track and zero preroll");
    options.movie_time = config.movie_time;
    switch (config.selector) {
    case OOA_IO_SELECT_AUTO: break;
    case OOA_IO_SELECT_INDEX: options.index = config.presentation; break;
    case OOA_IO_SELECT_ID: options.id = config.presentation; break;
    default: fail(OOA_INVALID_ARGUMENT, "ac4_mix", "unknown AC-4 selector");
    }
    options.mode = mode(config.mode);
    if (!(config.associated_gain_db <= 0))
        fail(OOA_INVALID_ARGUMENT, "ac4_mix", "expected an associated gain in dB, at most 0");
    options.associated_gain_db = config.associated_gain_db;
    if (config.switch_count && !config.switches)
        fail(OOA_INVALID_ARGUMENT, "ac4_mix", "missing AC-4 mix switches");
    for (std::uint32_t i = 0; i < config.switch_count; ++i) {
        const auto& change = config.switches[i];
        if (change.reserved || (i && options.switches.back().first >= change.au))
            fail(OOA_INVALID_ARGUMENT, "ac4_mix", "expected AC-4 switches with increasing AU and zero reserved");
        options.switches.emplace_back(change.au, mode(change.mode));
    }
    return options;
}

std::vector<std::uint32_t> speaker_roles(std::span<const Mix::Label> speakers) {
    using enum Mix::Label;
    const bool back = std::ranges::find(speakers, Lb) != speakers.end();
    std::vector<std::uint32_t> roles;
    roles.reserve(speakers.size());
    for (const auto speaker : speakers) {
        switch (speaker) {
        case L: roles.push_back(OOA_FRONT_LEFT); break;
        case R: roles.push_back(OOA_FRONT_RIGHT); break;
        case C: roles.push_back(OOA_CENTRE); break;
        case LFE: roles.push_back(OOA_LFE); break;
        case Ls: roles.push_back(back ? OOA_SIDE_LEFT : OOA_SURROUND_LEFT); break;
        case Rs: roles.push_back(back ? OOA_SIDE_RIGHT : OOA_SURROUND_RIGHT); break;
        case Lb: roles.push_back(OOA_REAR_LEFT); break;
        case Rb: roles.push_back(OOA_REAR_RIGHT); break;
        case Lw: roles.push_back(OOA_WIDE_LEFT); break;
        case Rw: roles.push_back(OOA_WIDE_RIGHT); break;
        case Tfl: roles.push_back(OOA_TOP_FRONT_LEFT); break;
        case Tfr: roles.push_back(OOA_TOP_FRONT_RIGHT); break;
        }
    }
    return roles;
}
} // namespace

Ac4MixReport decode_ac4_mix_file(const std::filesystem::path& path, const Ac4MixOptions& options,
                                 const Ac4MixSink& sink) {
    std::ifstream file(path, std::ios::binary);
    if (!file) fail(OOA_IO_ERROR, "ac4_mix", "cannot open input");
    Mix mixer;
    mixer.set_mode(options.mode);
    mixer.set_associated_gain_db(options.associated_gain_db);
    Ac4MixReport report;
    std::deque<std::uint64_t> pending;
    std::uint64_t transmissions{};
    const auto emit = [&](std::span<float> pcm) {
        sink.interval(report, pcm);
        pending.pop_front();
    };
    const auto consume = [&](const Ac4Inspection& info, Bytes data, std::uint64_t offset,
                             const ac4::Mp4Config* config) {
        const auto choice = config ? ac4::select_presentation(*config, info, options.index, options.id)
                                   : ac4::select_presentation(info, options.index, options.id);
        if (!choice.error.empty()) decode_error(offset, choice.error);
        if (report.switches < options.switches.size() && options.switches[report.switches].first == transmissions)
            mixer.set_mode(options.switches[report.switches++].second);
        const ac4::AsfDecoder::Input input{info, data, choice.index, options.index || options.id};
        if (transmissions++ == 0) {
            report.first_index = choice.index;
            report.first_count = info.frame.presentations;
            report.first_id = input.program().id;
        }
        // Queue one source position per codec frame, including the current
        // frame because the mixer can overflow without any lookahead.
        if (!mixer.assembling()) pending.push_back(offset);
        Mix::Result result;
        try {
            result = mixer.decode(input);
        } catch (const ac4::PcmOverflow& error) {
            decode_error(error.origin == ac4::PcmOverflow::filter ? pending[error.preceding] : pending.back(),
                         error.message);
        }
        if (!result.error.empty()) decode_error(pending.back(), result.error);
        if (mixer.assembling()) return;
        if (report.speakers.empty()) {
            report.main_group = result.main_group;
            report.associated_group = result.associated_group;
            report.associated_channels = mixer.associated_channels();
            report.classifier = mixer.associated_classifier();
            report.speakers = ac4::channel_labels(mixer.channel_mode());
            report.frame_rate_index = mixer.transmission_index();
            report.sample_rate = mixer.sample_rate();
            report.min_level = report.max_level = result.input.dialnorm_dbfs;
        }
        report.min_level = std::min(report.min_level, result.input.dialnorm_dbfs);
        report.max_level = std::max(report.max_level, result.input.dialnorm_dbfs);
        report.drc_frames += result.input.drc;
        report.dialogue_frames += result.input.dialogue;
        report.emdf_payloads += result.input.emdf_payloads;
        report.associated_frames += result.input.associated.has_value();
        if (!result.pcm.empty()) emit(result.pcm);
    };
    if (options.stream) read_movie(file, options, sink, consume);
    else read_raw(file, consume);
    if (mixer.assembling())
        fail(OOA_TRUNCATED, "ac4_mix", "truncated AC-4 audio fragment sequence", pending.back());
    try {
        for (auto tail = mixer.finish(); !tail.empty(); tail = mixer.finish()) emit(tail);
    } catch (const ac4::PcmOverflow& error) {
        decode_error(pending[error.preceding], error.message);
    }
    return report;
}

void ac4_mix(const std::filesystem::path& path, const ooa_io_ac4_mix_config& config, const PcmSink& sink) {
    const auto options = configure(config);
    std::optional<mp4::PcmEdits> edits;
    std::uint64_t units{}, position{};
    std::vector<std::uint32_t> roles;
    const auto timeline = [&](mp4::PcmTimeline plan) {
        std::int64_t end{};
        for (const auto& cut : plan.cuts) {
            if (cut.media.begin < end)
                fail(OOA_UNSUPPORTED, "ac4_timeline", "sequential PCM requires forward non-overlapping MP4 edits");
            end = cut.media.end;
        }
        edits.emplace(std::move(plan));
    };
    const auto silence_until = [&](unsigned rate, std::uint64_t destination) {
        static constexpr std::array<float, 8192> silence{};
        while (position < destination) {
            const auto frames = std::min<std::uint64_t>(destination - position, silence.size() / roles.size());
            sink(rate, roles, std::span(silence).first(frames * roles.size()));
            position += frames;
        }
    };
    const auto interval = [&](const Ac4MixReport& report, std::span<float> pcm) {
        if (++units <= config.preroll) return;
        if (roles.empty()) roles = speaker_roles(report.speakers);
        if (!edits) return sink(report.sample_rate, roles, pcm);
        const auto frames = static_cast<unsigned>(pcm.size() / roles.size());
        edits->write(frames, [&](std::uint64_t destination, std::size_t first, std::size_t n) {
            silence_until(report.sample_rate, destination);
            sink(report.sample_rate, roles, pcm.subspan(first * roles.size(), n * roles.size()));
            position += n;
        });
    };
    const auto report = decode_ac4_mix_file(path, options, {timeline, interval});
    if (edits) silence_until(report.sample_rate, edits->finish());
}

} // namespace ooa::io
