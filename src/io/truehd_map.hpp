// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "error.hpp"
#include "../cli/mp4_edits.hpp"
#include "../cli/packet_seek_source.hpp"
#include "../cli/truehd_container.hpp"
#include "../cli/truehd_raw.hpp"
#include "../container/reader.hpp"
#include <ooa/truehd_probe.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ooa::io {

// Logical bytes start at the first AU. Coded frames exclude encoder
// padding. Only the audible clock includes edits, repeats and empty edits.
struct TruehdMap {
    static constexpr uint64_t silence = UINT64_MAX;
    static constexpr bool both_rates(const ooa_io_config& options) {
        return options.truehd_render_flags & (OOA_TRUEHD_RENDER_96K | OOA_TRUEHD_BINAURAL_96K);
    }
    static constexpr bool supports(uint64_t rate, uint64_t frames_per_au, bool both, uint32_t filter_rate) {
        if (!both && rate != (filter_rate ? filter_rate : 48000u)) return false;
        return (rate == 48000 && frames_per_au == 40) || (rate == 96000 && frames_per_au == 80);
    }
    struct Run { uint64_t first, coded; };
    using Extent = cli::PacketSeekSource::Extent;

    uint32_t stream{}, rate{}, au_frames{};
    uint64_t bytes{}, coded_frames{}, frames{};
    // Assigned after projecting each independent programme to output frames.
    uint64_t first_frame{};
    bool missing_oamd{};
    std::vector<Run> runs;
    std::vector<Extent> extents;

    // The source index stores consecutive empty edits as one silent run.
    // Retain their movie phase separately when opening a 96 kHz movie.
    struct Gap { uint64_t source, output; };
    static std::vector<Gap> movie_gaps(const container::AudioTrack& track, uint32_t clock) try {
        std::vector<Gap> gaps;
        if (track.sample_rate != 96000) return gaps;
        uint64_t elapsed{};
        for (const auto& edit : track.edits) {
            if (edit.media_time == -1) {
                const auto length = [&](int hz) {
                    return static_cast<uint64_t>(cli::movie_frames(elapsed, edit.segment_duration, clock, {1, hz}));
                };
                if (const auto source = length(96000)) gaps.push_back({source, length(48000)});
            }
            elapsed += edit.segment_duration;
        }
        return gaps;
    } catch (const std::runtime_error& e) {
        throw container::ReadError(container::Status::invalid_data, e.what());
    }

    // The FIR keeps the even instants relative to the first AU. Project
    // each media range independently, including repeated edits. Silence
    // follows the movie clock even if a neighbouring edit vanishes.
    void to_headphone_clock(std::span<const Gap> gaps) {
        const auto half = [](uint64_t n) { return n / 2 + n % 2; };
        uint64_t output{};
        size_t kept{};
        for (size_t i = 0; i < runs.size(); ++i) {
            const auto [first, coded] = runs[i];
            const auto end = i + 1 < runs.size() ? runs[i + 1].first : frames;
            uint64_t count{};
            if (coded == silence) {
                for (auto left = end - first; left; gaps = gaps.subspan(1)) {
                    if (gaps.empty() || gaps.front().source > left)
                        fail(OOA_CORRUPT, "index", "TrueHD silence differs from movie edits");
                    left -= gaps.front().source;
                    count += gaps.front().output;
                }
            } else count = half(coded + (end - first)) - half(coded);
            if (!count) continue;
            runs[kept++] = {output, coded == silence ? silence : half(coded)};
            output += count;
        }
        runs.resize(kept);
        frames = output;
        coded_frames = half(coded_frames);
        rate = 48000;
        au_frames = 40;
    }
};

class TruehdSource {
    std::ifstream input_;
    const TruehdMap* current_{};
    std::optional<cli::PacketSeekSource> packets_;

public:
    explicit TruehdSource(const std::filesystem::path& path) : input_(path, std::ios::binary) {
        if (!input_) fail(OOA_IO_ERROR, "open_input", "cannot reopen TrueHD input");
    }
    TruehdSource(const TruehdSource&) = delete;
    TruehdSource& operator=(const TruehdSource&) = delete;

    void read_at(const TruehdMap& map, uint64_t offset, std::span<uint8_t> destination) {
        // One file descriptor for the lifetime of the cursor. Recreate the
        // cached physical position after a switch, including cancelled seeks.
        if (current_ != &map) {
            packets_.emplace(input_, map.extents, map.bytes);
            current_ = &map;
        }
        packets_->read_at(offset, destination);
    }
};

namespace truehd_map {

// A terminator is valid only at a verified residual block boundary. Decode
// the last restart interval as source signals, without a renderer or filters.
inline uint32_t tail_frames(cli::PacketSeekSource& packets, uint64_t first, uint64_t end,
                            uint32_t rate, uint32_t presentation, const ooa_api_v1& api) {
    ooa_truehd_config config{};
    config.struct_size = sizeof(config);
    config.presentation = presentation;
    if (rate != 48000)
        config.required_flags = presentation == OOA_TRUEHD_FOURTH ? OOA_TRUEHD_FOURTH_96K : OOA_TRUEHD_NATIVE_RATES;
    ooa_truehd_reader* reader{};
    const auto status = api.truehd_create(&config, &reader);
    if (status != OOA_OK) fail(status, "truehd_create", "cannot inspect TrueHD final interval");
    std::unique_ptr<ooa_truehd_reader, decltype(api.truehd_destroy)> worker(reader, api.truehd_destroy);
    const auto error = [&](ooa_status code, const char* op) {
        ooa_diagnostic diagnostic{};
        diagnostic.struct_size = sizeof(diagnostic);
        if (api.truehd_diagnostic(reader, &diagnostic) != OOA_OK || diagnostic.status != code)
            fail(code, op, "cannot decode TrueHD final interval");
        throw Failure{code, op, diagnostic.message ? diagnostic.message : "TrueHD decoding failed",
                      diagnostic.byte_known ? std::optional<uint64_t>(first + diagnostic.source_byte_offset)
                                            : std::nullopt,
                      diagnostic.stage, diagnostic.detail,
                      diagnostic.bit_known ? std::optional<uint64_t>(diagnostic.source_bit_offset)
                                           : std::nullopt};
    };

    std::array<uint8_t, 16384> buffer;
    uint32_t frames{};
    ooa_truehd_block block{};
    block.struct_size = sizeof(block);
    for (auto at = first; at < end;) {
        auto chunk = std::span(buffer).first(static_cast<size_t>(std::min<uint64_t>(buffer.size(), end - at)));
        packets.read_at(at, chunk);
        at += chunk.size();
        while (!chunk.empty()) {
            uint32_t used{};
            const auto s = api.truehd_push(reader, chunk.data(), static_cast<uint32_t>(chunk.size()), &used, &block);
            if (s == OOA_OK) frames = block.frames;
            else if (s != OOA_NEED_INPUT) error(s, "truehd_push");
            chunk = chunk.subspan(used);
        }
    }
    const auto finish = api.truehd_finish(reader, &block);
    if (finish != OOA_END) error(finish, "truehd_finish");
    return frames;
}

inline void silence(TruehdMap& map, uint64_t frames) {
    if (!frames) return;
    map.runs.push_back({map.frames, TruehdMap::silence});
    map.frames += frames;
}

inline void take(TruehdMap& map, TruehdContainer& demux, uint64_t from, uint64_t end) {
    while (from < end) {
        const auto count = static_cast<unsigned>(std::min<uint64_t>(UINT32_MAX, end - from));
        const auto slice = demux.take(count);
        if (slice.keep) {
            silence(map, slice.silence_before);
            if (map.runs.empty() || map.runs.back().coded == TruehdMap::silence ||
                map.runs.back().coded + (map.frames - map.runs.back().first) != from)
                map.runs.push_back({map.frames, from});
            map.frames += slice.frames;
        }
        from += slice.frames;
    }
}

// The caller can reuse a Matroska packet directory across independent programmes.
inline TruehdMap scan(std::ifstream& input, TruehdContainer* demux, const ooa_api_v1& api,
                      bool both_rates, uint32_t presentation, bool* has_oamd = nullptr, uint32_t filter_rate = 0) {
    TruehdMap map;
    if (demux) map.stream = demux->stream_index();
    TruehdProbe probe;
    uint64_t restart{};
    const auto append = [&](std::span<const uint8_t> bytes) {
        map.bytes += bytes.size();
        while (!bytes.empty()) {
            const auto result = probe.push(bytes);
            if (result.status == TruehdStatus::error) {
                const auto status = result.error.starts_with("unsupported_") ? OOA_UNSUPPORTED : OOA_CORRUPT;
                fail(status, "truehd_probe", std::string(result.error), result.byte_offset);
            }
            if (result.status == TruehdStatus::need_input) break;
            if (result.unit.major) {
                restart = result.byte_offset;
                const auto& format = probe.presentations();
                if (presentation == OOA_TRUEHD_FOURTH && !format.masks[3])
                    fail(OOA_NOT_FOUND, "truehd_probe", "missing_fourth_presentation", restart);
                if (presentation == OOA_TRUEHD_FOURTH &&
                    !TruehdMap::supports(format.sample_rate, format.samples_per_unit, both_rates, filter_rate))
                    fail(OOA_UNSUPPORTED, "truehd_probe", both_rates ? "requires_48_or_96khz" :
                         filter_rate == 96000 ? "requires_96khz" : "requires_48khz", restart);
                map.rate = format.sample_rate;
                map.au_frames = format.samples_per_unit;
            }
            // A partial render can stop before finish() would diagnose a
            // programme with no OAMD. Check the first binding at scan time.
            if (has_oamd && !*has_oamd && !result.unit.extra_data.empty()) {
                OamdDecoder decoder;
                *has_oamd = read_truehd_metadata(probe.presentations(), result.unit, decoder).oamd.has_value();
            }
            if (map.coded_frames > uint64_t{INT64_MAX} - map.au_frames)
                fail(OOA_CORRUPT, "truehd_probe", "TrueHD sample clock overflow", result.byte_offset);
            map.coded_frames += map.au_frames;
            bytes = bytes.subspan(result.consumed_bytes);
        }
    };

    cli::PacketSeekSource packets(input);
    uint64_t mapped{};
    if (demux) {
        for (;;) {
            // Whole AUs, possibly joined from several packets. Map each
            // demuxed packet to its file bytes as it arrives.
            const auto packet = demux->next([&packets](uint64_t offset, size_t size) { packets.add(offset, size); });
            if (packet.empty()) break;
            append(packet);
            // Leave the final AU pending until its exact length is known.
            const auto until = map.coded_frames - map.au_frames;
            truehd_map::take(map, *demux, mapped, until);
            mapped = until;
        }
    } else {
        cli::TruehdRawInput::index(input, packets, append);
    }

    const auto end = probe.finish();
    if (end.status != TruehdStatus::end)
        fail(OOA_TRUNCATED, "truehd_probe", std::string(end.error), end.byte_offset);
    const auto last = tail_frames(packets, restart, map.bytes, map.rate, presentation, api);
    map.coded_frames -= map.au_frames - last;
    map.extents = packets.extents();
    if (demux) {
        truehd_map::take(map, *demux, mapped, map.coded_frames);
        const auto frontier = static_cast<int64_t>(map.coded_frames);
        for (const auto start : demux->replay_starts()) {
            const auto first = std::min(start, frontier);
            demux->replay(first, frontier, 0);
            truehd_map::take(map, *demux, static_cast<uint64_t>(first), map.coded_frames);
        }
        truehd_map::silence(map, demux->remaining_silence());
    } else {
        map.frames = map.coded_frames;
        map.runs.push_back({0, 0});
    }
    return map;
}

} // namespace truehd_map

inline std::vector<TruehdMap> build_truehd_maps(const std::filesystem::path& path, const ooa_io_config& options,
                                                const ooa_api_v1& api) try {
    const auto stream = options.stream;
    std::ifstream input(path, std::ios::binary);
    if (!input) fail(OOA_IO_ERROR, "open_input", "cannot open TrueHD input");
    std::optional<TruehdContainer> demux;
    // Match directory selection even when a long MP4 prefix precedes ftyp.
    if (!options.truehd_segment_mode && cli::TruehdRawInput::recognizes(input)) {
        if (stream != OOA_IO_AUTO_STREAM && stream != 0)
            fail(OOA_NOT_FOUND, "select_stream", "raw TrueHD has only stream 0");
        input.clear();
        if (!input.seekg(0)) fail(OOA_IO_ERROR, "read", "cannot rewind TrueHD input");
    } else {
        std::optional<unsigned> segment;
        if (options.truehd_segment_mode) segment = options.truehd_segment;
        demux.emplace(path, stream, segment);
    }

    std::vector<TruehdMap> maps;
    do {
        bool has_oamd{};
        maps.push_back(truehd_map::scan(input, demux ? &*demux : nullptr, api,
                                        TruehdMap::both_rates(options), OOA_TRUEHD_FOURTH,
                                        options.truehd_segment_mode ? &has_oamd : nullptr, options.binaural_sample_rate));
        maps.back().missing_oamd = options.truehd_segment_mode && !has_oamd;
    } while (options.truehd_segment_mode == OOA_IO_TRUEHD_ALL_SEGMENTS && demux->next_segment());
    return maps;
} catch (const TruehdContainer::SegmentNotFound& e) {
    fail(OOA_NOT_FOUND, "select_segment", e.what());
}

} // namespace ooa::io
