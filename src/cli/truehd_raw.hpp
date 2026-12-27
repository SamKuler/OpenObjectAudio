// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "packet_seek_source.hpp"
#include "../container/reader.hpp"
#include "../eac3_crc.hpp"
#include <ooa/eac3_access_unit.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <istream>
#include <numeric>
#include <optional>
#include <span>
#include <stdexcept>

namespace cli {

// Dolby TrueHD high-level bitstream description §§5.2–5.4. An ordinary
// 272-word AU can start with 0x0110, so the sync at byte 4 takes priority.
class TruehdRawInput {
    using Bytes = std::span<const std::uint8_t>;
    static constexpr std::size_t timestamp_bytes = 16;

    static bool has_major_sync(Bytes bytes) {
        return bytes.size() >= 8 && bytes[4] == 0xf8 && bytes[5] == 0x72 &&
               bytes[6] == 0x6f && bytes[7] == 0xba;
    }

    static std::optional<ooa::Eac3SyncframeHeader> companion_header(Bytes bytes) {
        const auto [error, header] = ooa::parse_eac3_syncframe_header(bytes);
        if (error == ooa::Eac3Error::none && header.stream_type == ooa::Eac3StreamType::ac3_core &&
            header.byte_order == ooa::Eac3ByteOrder::big_endian && header.sample_rate_hz == 48000)
            return header;
        return {};
    }

    static std::size_t read(std::istream& file, std::span<std::uint8_t> bytes) {
        file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (file.bad()) throw std::runtime_error("FBA read error");
        return static_cast<std::size_t>(file.gcount());
    }

    // A companion file starts with a complete AC-3 syncframe immediately
    // followed by FBA major sync. Never search audio data for a syncword.
    static std::size_t head(std::istream& file, std::span<std::uint8_t> bytes,
                            std::optional<ooa::Eac3SyncframeHeader>& companion) {
        auto n = read(file, bytes.first(timestamp_bytes + 8));
        if (const auto header = companion_header(bytes.first(n))) {
            const std::size_t size = header->frame_bytes;
            n += read(file, bytes.first(size + 8).subspan(n));
            if (n == size + 8 && has_major_sync(bytes.subspan(size))) companion = header;
        }
        return n;
    }

    std::optional<std::size_t> prefix_;
    std::array<std::uint8_t, 16384> buffer_;
    std::optional<ooa::Eac3SyncframeHeader> companion_;
    std::uint64_t companion_bytes_{}, companion_frames_{}, position_{};

    // At a cut, the first FBA AU can trail its AC-3 frame by less
    // than one AU. Possible times until the next companion form a
    // closed interval on the common 48 kHz clock, in steps of 8 ticks.
    static constexpr int au_ticks = 40, step = std::gcd(1536, au_ticks);
    int earliest_{step - au_ticks}, latest_{};

    Bytes interleaved(std::istream& file, std::size_t have) {
        const auto fill = [&](std::size_t n) {
            if (have < n) have += read(file, std::span(buffer_).first(n).subspan(have));
            return have >= n;
        };
        using ooa::container::ReadError;
        using ooa::container::Status;
        if (!fill(2) && !have) return {};
        std::size_t offset{};
        // Dolby §§3, 4.5.2. At an ambiguous boundary, byte 4 bit 6 is
        // set for both FBA forms (0xf8 or restart_nonexistent[0]).
        // AC-3 at 48 kHz has fscod=00, even when the FBA length is 0x0b77.
        if (earliest_ <= 0 && latest_ > 0 && fill(5) && (buffer_[4] & 0x40))
            earliest_ = step;
        if (earliest_ <= 0) {
            auto header = companion_;
            if (companion_frames_) {
                fill(7);
                header = companion_header(Bytes(buffer_).first(have));
                if (!header) throw ReadError({Status::invalid_data, position_, "expected AC-3 companion"});
            }
            offset = header->frame_bytes;
            if (!fill(offset)) throw ReadError({Status::invalid_data, position_, "truncated AC-3 companion"});
            if (!ooa::eac3::valid_crc(Bytes(buffer_).first(offset)))
                throw ReadError({Status::invalid_data, position_, "AC-3 companion CRC error"});
            if (header->audio_coding_mode != companion_->audio_coding_mode ||
                header->lfe_on != companion_->lfe_on || header->bitstream_id != companion_->bitstream_id)
                throw ReadError({Status::unsupported, position_, "AC-3 companion configuration changed"});
            position_ += offset;
            companion_bytes_ += offset;
            ++companion_frames_;
            // Retain only phases in which the companion is due now.
            earliest_ += header->sample_count();
            latest_ = std::min(latest_, 0) + header->sample_count();
        }
        if (!fill(offset + 2)) throw ReadError({Status::invalid_data, position_, "missing TrueHD AU"});
        const auto size = 2u * (((buffer_[offset] & 15u) << 8) | buffer_[offset + 1]);
        if (size < 8 || !fill(offset + size))
            throw ReadError({Status::invalid_data, position_, "invalid or truncated TrueHD AU"});
        const auto au = Bytes(buffer_).subspan(offset, size);
        if (has_major_sync(au) && size > 8 && (au[8] >> 4) > 2)
            throw ReadError({Status::unsupported, position_, "AC-3 interleaving requires 48, 96 or 192 kHz TrueHD"});
        position_ += size;
        earliest_ -= au_ticks;
        latest_ -= au_ticks;
        return au;
    }

public:
    // Inspect the first read of a raw file, never a demuxed packet.
    static std::size_t prefix_size(Bytes bytes) {
        return bytes.size() >= 2 && bytes[0] == 1 && bytes[1] == 0x10 && !has_major_sync(bytes)
            ? timestamp_bytes : 0;
    }

    static bool recognizes(std::istream& file) {
        // AC-3 at 48 kHz is at most 640 kb/s x 32 ms = 2560 bytes.
        std::array<std::uint8_t, 2560 + 8> first;
        std::optional<ooa::Eac3SyncframeHeader> companion;
        const auto bytes = Bytes(first).first(head(file, first, companion));
        const auto offset = prefix_size(bytes);
        return companion || (bytes.size() >= offset && has_major_sync(bytes.subspan(offset)));
    }

    // Container replay uses the same storage instead of reading a raw file.
    std::span<std::uint8_t> writable() {
        return std::span(buffer_).subspan(prefix_.value_or(0));
    }

    // Preserve the timestamp at the front of the buffer. The decoder and
    // its index see only elementary AU bytes, even on non-seekable input.
    Bytes next(std::istream& file) {
        auto bytes = writable();
        std::size_t have{};
        if (!prefix_) {
            have = head(file, bytes, companion_);
            prefix_ = prefix_size(bytes.first(have));
            if (have < *prefix_) throw std::runtime_error("TrueHD AU at byte 0: short_timestamp");
            bytes = bytes.subspan(*prefix_);
            have -= *prefix_;
        }
        if (companion_) return interleaved(file, have);
        return bytes.first(have + read(file, bytes.subspan(have)));
    }

    // Both the seek command and file cursors replay a contiguous FBA
    // address space. Only timestamp and companion bytes create gaps.
    static void index(std::istream& file, PacketSeekSource& packets, const auto& append) {
        TruehdRawInput raw;
        std::uint64_t logical{};
        while (file) {
            const auto bytes = raw.next(file);
            if (bytes.empty()) break;
            packets.add(logical + raw.timestamp().size() + raw.companion_bytes(), bytes.size());
            logical += bytes.size();
            append(bytes);
        }
        if (!file.eof()) throw std::runtime_error("FBA read failed");
        file.clear();
    }

    Bytes timestamp() const { return Bytes(buffer_).first(prefix_.value_or(0)); }
    std::uint64_t companion_frames() const { return companion_frames_; }
    std::uint64_t companion_bytes() const { return companion_bytes_; }
};

} // namespace cli
