// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_xll.hpp>

#include "xll.hpp"

#include <array>
#include <ranges>

namespace ooa {
namespace {
namespace xll = dts::xll;

// Tables 4-2 and 6-20. A NULL slot occupies a logical index but carries
// no XLL bytes or channel sets. Keep the live chunks' original indices.
auto channel_chunks(const DtsUhdDirectory& directory) {
    return std::span(directory.audio).subspan(1) |
           std::views::filter([](const auto& chunk) { return chunk.id != 0; });
}

// TS 103 491 Table 4-2. After PBR reassembly each playable FTOC
// interval carries one logical XLL frame, including all channel sets.
DtsXllFrame read_frame(const DtsUhdDirectory& directory) {
    if (directory.audio.empty() || directory.audio.front().id == 0x41 || directory.audio.front().id == 0x42)
        throw std::string_view("missing_dts_uhd_xll_header");
    if (directory.audio.front().id != 0x40)
        throw std::string_view("unsupported_dts_uhd_audio_codec");
    const auto bytes = directory.audio.front().bytes;
    std::uint64_t size = bytes.size();
    unsigned count = 0;
    for (const auto& chunk : channel_chunks(directory)) {
        if (chunk.id != 0x41 && chunk.id != 0x42)
            throw std::string_view("unsupported_dts_uhd_xll_chunk");
        count += chunk.id == 0x41 ? 1 : 2;
        size += chunk.bytes.size();
    }
    if (!count || count > 16) throw std::string_view("invalid_dts_uhd_xll_extent");
    // Chunk IDs are known even when the waveforms are still in flight.
    if (directory.pbr && directory.pbr->muted) return {};
    const auto header = xll::read_uhd_header(bytes, true);
    if (!header) throw std::string_view("truncated_dts_xll_data");
    auto frame = *header;
    // TS 102 114 §8.3.1 counts segment samples per frequency band.
    // TS 103 491 §6.4.6 counts full-rate samples over the FTOC interval.
    if (directory.sample_rate > 192000) throw std::string_view("unsupported_dts_xll_bands");
    frame.bands = directory.sample_rate > 96000 ? 2 : 1;
    const auto samples = frame.segments * frame.samples_per_segment;
    if (frame.samples_per_segment > (directory.sample_rate <= 48000 ? 256U : 512U) ||
        samples > 8192 || samples * frame.bands != directory.samples)
        throw std::string_view("invalid_dts_uhd_xll_duration");

    if (size != frame.byte_count || count != frame.channel_sets)
        throw std::string_view("invalid_dts_uhd_xll_extent");
    return frame;
}

// §4.4. Each chunk has its own navigation index at the end. For 0x42
// retain TS 102 114 §8.2.6 segment ordering across both sets.
void decode_chunk(const DtsUhdAudioChunk& chunk, const DtsXllFrame& frame, DtsUhdXllResult& result) {
    auto data = chunk.bytes;
    std::array<xll::ChannelSet, 2> headers;
    auto sets = std::span(headers).first(chunk.id == 0x41 ? 1 : 2);
    unsigned channels = 0;
    for (auto& set : sets) {
        set = xll::read_set(data, frame, result.sample_rate, xll::Carrier::uhd);
        channels += set.channels;
    }

    const auto samples = frame.segments * frame.samples_per_segment;
    std::vector<std::int32_t> storage(channels * result.frames);
    auto low = std::span(storage).first(channels * samples);
    auto high = std::span(storage).subspan(low.size());
    for (auto& set : sets) set.bind_planes(low, high, samples);
    if (!xll::decode_segments(data, frame, sets, xll::Carrier::uhd).empty())
        throw std::string_view("invalid_dts_uhd_xll_chunk_size");

    std::vector<std::int32_t> joined(frame.bands == 2 ? result.frames : 0);
    unsigned channel = 0;
    for (const auto& set : sets) {
        for (unsigned ch = 0; ch < set.channels; ++ch) {
            auto& signal = result.signals.emplace_back();
            signal.chunk_index = chunk.index;
            signal.channel_index = channel++;
            signal.pcm.resize(result.frames);
            set.write_pcm(ch, joined, signal.pcm, 1);
        }
    }
}
} // namespace

DtsUhdXllResult decode_dts_uhd_xll(const DtsUhdDirectory& directory) try {
    const auto frame = read_frame(directory);
    DtsUhdXllResult result;
    result.sample_rate = directory.sample_rate;
    result.frames = directory.samples;
    if (directory.pbr && directory.pbr->muted) {
        result.muted = true;
        return result;
    }
    for (const auto& chunk : channel_chunks(directory))
        decode_chunk(chunk, frame, result);
    return result;
} catch (std::string_view error) {
    return {error};
}

} // namespace ooa
