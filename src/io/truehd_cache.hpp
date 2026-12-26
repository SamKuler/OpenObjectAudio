// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "truehd_map.hpp"
#include "file_identity.hpp"
#include "../audio_math.hpp"
#include "../byte_order.hpp"
#include "../cli/media.hpp"
#include "../container/matroska_audio.hpp"
#include "../cli/wave.hpp"

namespace ooa::io::cache {
namespace fs = std::filesystem;

// Local, reconstructible metadata only. All fields except the marker and
// trailing CRC are little-endian 64-bit integers. No decoder state or PCM.
constexpr std::string_view marker = "OOA-TrueHD-Index";
constexpr uint64_t version = 3, header_words = 18;
constexpr uint64_t max_bytes = 256ull << 20;

// A fragmented MP4 stores its sample table outside moov. Hash the selected
// track's resolved runs before releasing the directory. The MP4 reader has
// already checked tfdt continuity. The origin and durations determine all
// timestamps, including which coded samples an absolute edit selects.
inline std::optional<uint32_t> movie_index(const cli::InputContext& input, uint32_t stream) {
    if (!input) return {};
    const auto track = std::ranges::find(input.file().tracks, stream, &container::AudioTrack::index);
    if (track->status != container::Status::ok) throw container::ReadError(*track);
    if (!input.mov()) return {};
    uint32_t crc{};
    if (track->fragmented) {
        std::array<uint8_t, 8> origin;
        write_le(origin.data(), static_cast<uint64_t>(*track->packets.front().pts));
        crc = crc32_ieee_le(origin, crc);
        std::array<uint8_t, 16> sample;
        for (const auto& packet : track->packets) {
            write_le(sample.data(), packet.offset);
            write_le(sample.data() + 8, packet.size);
            write_le(sample.data() + 12, static_cast<uint32_t>(packet.duration));
            crc = crc32_ieee_le(sample, crc);
        }
    }
    return crc;
}

// Filesystems can give two writes the same ctime. Include the actual
// edit lists and sample tables, wherever the movie box is placed. For raw
// and Matroska inputs sample both ends without walking the entire stream.
inline uint32_t source_checksum(const fs::path& path, uint64_t size, std::optional<uint32_t> movie) {
    std::ifstream file(path, std::ios::binary);
    std::array<uint8_t, 65536> buffer;
    auto crc = movie.value_or(0);
    const auto append = [&](uint64_t begin, uint64_t end) {
        file.seekg(static_cast<std::streamoff>(begin));
        while (begin < end) {
            const auto count = std::min<uint64_t>(end - begin, buffer.size());
            if (!file.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(count)))
                fail(OOA_IO_ERROR, "index", "cannot verify TrueHD source");
            crc = crc32_ieee_le(std::span(buffer).first(static_cast<size_t>(count)), crc);
            begin += count;
        }
    };
    if (movie) {
        const auto [begin, end] = cli::movie_metadata_range(file, static_cast<int64_t>(size));
        append(begin, end);
    } else {
        const auto head = std::min<uint64_t>(size, buffer.size());
        append(0, head);
        append(std::max(head, size - head), size);
    }
    return crc;
}

inline bool valid(const TruehdMap& m, uint64_t size) {
    if (!m.bytes || !m.coded_frames || m.coded_frames > INT64_MAX ||
        m.frames > INT64_MAX || m.extents.empty() || m.extents.front().logical ||
        (m.runs.empty() ? m.frames != 0 : m.runs.front().first != 0)) return false;
    // The first extent may be a shared Matroska prefix, stored once.
    uint64_t stored = m.bytes;
    for (size_t i = 0; i < m.extents.size(); ++i) {
        const auto [logical, physical] = m.extents[i];
        const auto end = i + 1 == m.extents.size() ? m.bytes : m.extents[i+1].logical;
        if (end <= logical || physical > size || end - logical > size - physical) return false;
        if (i && physical == m.extents.front().physical && end - logical == m.extents[1].logical &&
            end - logical <= container::matroska::prefix_byte_limit)
            stored -= end - logical;
    }
    if (stored > size) return false;
    for (size_t i = 0; i < m.runs.size(); ++i) {
        const auto [first, coded] = m.runs[i];
        const auto end = i + 1 == m.runs.size() ? m.frames : m.runs[i+1].first;
        if (end <= first || (coded != TruehdMap::silence &&
            (coded > m.coded_frames || end - first > m.coded_frames - coded))) return false;
    }
    return true;
}

inline std::optional<TruehdMap> load(const fs::path& path, const FileIdentity& source,
                                     uint32_t stream, uint32_t source_crc, bool allow_96k) {
    if (!fs::is_regular_file(fs::symlink_status(path)))
        fail(OOA_IO_ERROR, "index", "expected a regular index file");
    std::ifstream input(path, std::ios::binary);
    std::array<char, marker.size()> magic;
    if (!input.read(magic.data(), magic.size()) || std::string_view(magic.data(), magic.size()) != marker)
        fail(OOA_IO_ERROR, "index", "index path already contains an unrelated file");
    const auto length = fs::file_size(path);
    if (length > max_bytes || length < marker.size() + header_words * 8 + 4) return {};
    std::vector<uint8_t> data(length - marker.size() - 4);
    uint8_t trailer[4];
    if (!input.read(reinterpret_cast<char*>(data.data()), data.size()) ||
        !input.read(reinterpret_cast<char*>(trailer), sizeof(trailer)) ||
        read_le<uint32_t>(trailer) != crc32_ieee_le(data)) return {};
    size_t pos{};
    const auto word = [&] {
        const auto value = read_le<uint64_t>(data.data() + pos);
        pos += 8;
        return value;
    };
    if (word() != version || word() != source.device || word() != source.file || word() != source.bytes ||
        word() != static_cast<uint64_t>(source.modified) || word() != static_cast<uint64_t>(source.fraction) ||
        word() != static_cast<uint64_t>(source.changed) || word() != static_cast<uint64_t>(source.change_fraction) ||
        word() != stream || word() != OOA_TRUEHD_FOURTH || word() != source_crc) return {};
    TruehdMap m;
    m.stream = stream;
    const auto rate = word(), au = word();
    if (!TruehdMap::supports(rate, au, allow_96k)) return {};
    m.rate = static_cast<uint32_t>(rate);
    m.au_frames = static_cast<uint32_t>(au);
    m.bytes = word();
    m.coded_frames = word();
    m.frames = word();
    const auto extents = word(), runs = word();
    const auto records = data.size() - pos;
    if (records % 16 || extents > records / 16 || runs != records / 16 - extents) return {};
    m.extents.reserve(extents);
    m.runs.reserve(runs);
    for (uint64_t i = 0; i < extents; ++i) m.extents.push_back({word(), word()});
    for (uint64_t i = 0; i < runs; ++i) m.runs.push_back({word(), word()});
    if (!valid(m, source.bytes)) return {};
    return m;
}

inline void store(const fs::path& path, const FileIdentity& source, const TruehdMap& m,
                  uint32_t source_crc, bool replace, cli::Outputs* batch) {
    const auto size = header_words * 8 + (m.extents.size() + m.runs.size()) * 16;
    if (size + marker.size() + 4 > max_bytes)
        fail(OOA_LIMIT_EXCEEDED, "index", "TrueHD disk index exceeds 256 MiB");
    std::vector<uint8_t> data(size);
    size_t pos{};
    const auto word = [&](uint64_t value) {
        write_le(data.data() + pos, value);
        pos += 8;
    };
    word(version);
    word(source.device); word(source.file); word(source.bytes);
    word(static_cast<uint64_t>(source.modified)); word(static_cast<uint64_t>(source.fraction));
    word(static_cast<uint64_t>(source.changed)); word(static_cast<uint64_t>(source.change_fraction));
    word(m.stream); word(OOA_TRUEHD_FOURTH); word(source_crc);
    word(m.rate); word(m.au_frames); word(m.bytes); word(m.coded_frames); word(m.frames);
    word(m.extents.size()); word(m.runs.size());
    for (const auto& extent : m.extents) { word(extent.logical); word(extent.physical); }
    for (const auto& run : m.runs) { word(run.first); word(run.coded); }
    uint8_t trailer[4];
    write_le(trailer, crc32_ieee_le(data));
    // Publish a new adjacent cache and WAV in one transaction. Filesystem
    // aliasing (case folding or Unicode normalization) must roll back both.
    std::optional<cli::Outputs> local;
    if (!batch || replace) {
        local.emplace(path, replace);
        batch = &*local;
    }
    std::ofstream file(batch->stage(path), std::ios::binary);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file.write(marker.data(), marker.size());
    file.write(reinterpret_cast<const char*>(data.data()), data.size());
    file.write(reinterpret_cast<const char*>(trailer), sizeof(trailer));
    file.close();
    if (local) local->publish();
}

inline TruehdMap get(const fs::path& input, const FileIdentity& source, uint32_t stream,
                     const fs::path& path, std::optional<uint32_t> movie, const ooa_api_v1& api,
                     bool allow_96k, ooa_io_stats& stats, cli::Outputs* batch) {
    const auto source_crc = path.empty() ? 0u : source_checksum(input, source.bytes, movie);
    const bool replace = !path.empty() && fs::exists(fs::symlink_status(path));
    if (replace) {
        if (auto m = load(path, source, stream, source_crc, allow_96k)) {
            stats.index_reused = 1;
            return std::move(*m);
        }
    }
    auto map = build_truehd_map(input, stream, api, allow_96k);
    stats.scan_bytes = map.bytes;
    if (!path.empty()) {
        source.verify(input);
        store(path, source, map, source_crc, replace, batch);
    }
    return map;
}

} // namespace ooa::io::cache
