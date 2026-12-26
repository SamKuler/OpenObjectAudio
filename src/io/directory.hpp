// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "error.hpp"
#include "../cli/programmes.hpp"
#include "../cli/truehd_raw.hpp"
#include <algorithm>
#include <fstream>

namespace ooa::io {

inline cli::InputContext open_directory(const std::filesystem::path &path) {
    if (!std::filesystem::is_regular_file(path))
        fail(OOA_INVALID_ARGUMENT, "open_input", "expected a local regular file");
    std::ifstream raw(path, std::ios::binary);
    if (cli::TruehdRawInput::recognizes(raw)) return {};
    auto input = cli::open_input(path);
    if (!input.raw_eac3() && !input.matroska() && !input.mov())
        fail(OOA_UNSUPPORTED, "open_input", "expected E-AC-3, TrueHD, Matroska or MP4");
    return input;
}

inline uint32_t select_audio(const cli::InputContext& input, uint32_t stream) {
    if (!input) {
        if (stream != OOA_IO_AUTO_STREAM && stream != 0)
            fail(OOA_NOT_FOUND, "select_stream", "raw TrueHD has only stream 0");
        return 0;
    }
    const auto usable = [](const container::AudioTrack &track) {
        return !track.encrypted && (track.codec == container::Codec::truehd ||
                                    track.codec == container::Codec::eac3);
    };
    if (stream == OOA_IO_AUTO_STREAM) {
        std::string candidates;
        for (const auto &track : input.file().tracks) {
            if (!usable(track)) continue;
            const auto i = track.index;
            if (stream != OOA_IO_AUTO_STREAM) {
                if (candidates.empty()) candidates = std::to_string(stream);
                candidates += ", " + std::to_string(i);
            }
            stream = i;
        }
        if (stream == OOA_IO_AUTO_STREAM)
            fail(OOA_UNSUPPORTED, "select_stream", "no supported unencrypted audio stream");
        if (!candidates.empty())
            fail(OOA_INVALID_ARGUMENT, "select_stream", "select one audio stream from " + candidates);
    } else {
        if (stream >= input.file().track_count)
            fail(OOA_NOT_FOUND, "select_stream", "stream " + std::to_string(stream) + " is absent");
        const auto &tracks = input.file().tracks;
        const auto selected = std::ranges::find(tracks, stream, &container::AudioTrack::index);
        if (selected == tracks.end())
            fail(OOA_INVALID_ARGUMENT, "select_stream", "stream " + std::to_string(stream) + " is not audio");
        if (!usable(*selected))
            fail(OOA_UNSUPPORTED, "select_stream", "stream " + std::to_string(stream) +
                                                   " has an unsupported codec, encryption or container");
    }
    return stream;
}

inline bool is_truehd(const cli::InputContext& input, uint32_t stream) {
    return !input || std::ranges::any_of(input.file().tracks, [stream](const auto &track) {
        return track.index == stream && track.codec == container::Codec::truehd;
    });
}

inline cli::InputFile eac3_audio(cli::InputContext input, uint32_t stream) {
    return cli::InputFile(std::move(input), stream);
}

inline void probe(const std::filesystem::path &path, const ooa_io_probe_config &config) {
    auto input = open_directory(path);
    if (config.on_stream && !input) {
        const ooa_io_stream row{sizeof(ooa_io_stream), 0, 0, 0, 1, "truehd", nullptr, nullptr};
        const auto status = config.on_stream(config.user, &row);
        if (status != OOA_OK) fail(status, "on_stream", "stream callback aborted probe");
    }
    if (config.on_stream && input) {
        for (const auto &track : input.file().tracks) {
            const ooa_io_stream row{
                sizeof(ooa_io_stream), track.index, track.sample_rate, track.channels, track.is_default,
                container::codec_name(track), track.language.empty() ? nullptr : track.language.c_str(),
                track.name.empty() ? nullptr : track.name.c_str()};
            const auto status = config.on_stream(config.user, &row);
            if (status != OOA_OK) fail(status, "on_stream", "stream callback aborted probe");
        }
    }
    if (!config.on_programme) return;

    const auto stream = select_audio(input, config.stream);
    if (is_truehd(input, stream)) {
        if (config.programme_known)
            fail(OOA_UNSUPPORTED, "select_programme", "TrueHD has presentations, not E-AC-3 programmes");
        return;
    }
    auto audio = eac3_audio(std::move(input), stream);
    const auto info = cli::first_programmes(audio.mov(), [&](cli::Packet &packet) { return audio.read_demuxed(packet); },
                                            [&](ooa_status code, const char *error, std::optional<uint64_t> offset) {
                                                if (audio.mov() && offset)
                                                    *offset += audio.stream().packets.front().offset;
                                                fail(code, "first_access_unit", error, offset);
                                            });
    if (config.programme_known && config.programme >= info.independent_substreams)
        fail(OOA_NOT_FOUND, "select_programme", "programme " + std::to_string(config.programme) +
                                               " is absent from the first access unit");
    for (uint32_t id = 0; id < info.independent_substreams; ++id) {
        if (config.programme_known && id != config.programme) continue;
        const ooa_io_programme row{sizeof(ooa_io_programme), static_cast<uint32_t>(audio.stream().index), id,
                                   info.sample_rate_hz, info.programmes[id].dependent_substreams};
        const auto status = config.on_programme(config.user, &row);
        if (status != OOA_OK) fail(status, "on_programme", "programme callback aborted probe");
    }
}

} // namespace ooa::io
