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
class TruehdFraming {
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

    std::optional<ooa::Eac3SyncframeHeader> companion_;
    std::uint64_t companion_bytes_{}, companion_frames_{};

    // At a cut, the first FBA AU can trail its AC-3 frame by less
    // than one AU. Possible times until the next companion form a
    // closed interval on the common 48 kHz clock, in steps of 8 ticks.
    static constexpr int au_ticks = 40, step = std::gcd(1536, au_ticks);
    int earliest_{step - au_ticks}, latest_{};

    std::size_t companion_size(std::uint64_t position, auto& peek) {
        using ooa::container::ReadError;
        using ooa::container::Status;
        // Dolby §§3, 4.5.2. At an ambiguous boundary, byte 4 bit 6 is
        // set for both FBA forms (0xf8 or restart_nonexistent[0]).
        // AC-3 at 48 kHz has fscod=00, even when the FBA length is 0x0b77.
        if (earliest_ <= 0 && latest_ > 0) {
            const auto bytes = peek(5);
            if (bytes.size() >= 5 && (bytes[4] & 0x40)) earliest_ = step;
        }
        if (earliest_ > 0) return 0;
        const auto header = companion_frames_ ? companion_header(peek(7)) : companion_;
        if (!header) throw ReadError({Status::invalid_data, position, "expected AC-3 companion"});
        const auto bytes = peek(header->frame_bytes);
        if (bytes.size() < header->frame_bytes)
            throw ReadError({Status::invalid_data, position, "truncated AC-3 companion"});
        if (!ooa::eac3::valid_crc(bytes.first(header->frame_bytes)))
            throw ReadError({Status::invalid_data, position, "AC-3 companion CRC error"});
        if (header->audio_coding_mode != companion_->audio_coding_mode ||
            header->lfe_on != companion_->lfe_on || header->bitstream_id != companion_->bitstream_id)
            throw ReadError({Status::unsupported, position, "AC-3 companion configuration changed"});
        companion_bytes_ += header->frame_bytes;
        ++companion_frames_;
        // Retain only phases in which the companion is due now.
        earliest_ += header->sample_count();
        latest_ = std::min(latest_, 0) + header->sample_count();
        return header->frame_bytes;
    }

public:
    // Only raw files may start with a timestamp or with AC-3 followed
    // immediately by FBA major sync. Each peek starts at the current file
    // position and can invalidate the previous span on a buffer refill.
    std::size_t start(auto&& peek) {
        const auto bytes = peek(timestamp_bytes + 8);
        if (const auto header = companion_header(bytes)) {
            const std::size_t size = header->frame_bytes;
            const auto first = peek(size + 8);
            if (first.size() >= size && has_major_sync(first.subspan(size))) companion_ = header;
            return 0;
        }
        return bytes.size() >= 2 && bytes[0] == 1 && bytes[1] == 0x10 && !has_major_sync(bytes)
            ? timestamp_bytes : 0;
    }

    struct Unit {
        std::size_t companion_bytes;
        Bytes audio;
    };

    Unit unit(std::uint64_t position, auto&& peek) {
        using ooa::container::ReadError;
        using ooa::container::Status;
        const auto offset = companion_ ? companion_size(position, peek) : 0;
        position += offset;
        const auto header = peek(offset + (companion_ ? 7 : 2)).subspan(offset);
        if (header.size() < 2) throw ReadError({Status::invalid_data, position, "missing TrueHD AU"});
        if (companion_ && companion_header(header))
            throw ReadError({Status::invalid_data, position, "unexpected AC-3 companion"});
        const auto size = 2u * (((header[0] & 15u) << 8) | header[1]);
        const auto bytes = peek(offset + size);
        if (size < 8 || bytes.size() < offset + size)
            throw ReadError({Status::invalid_data, position, "invalid or truncated TrueHD AU"});
        const auto au = bytes.subspan(offset, size);
        if (companion_) {
            if (has_major_sync(au) && size > 8 && (au[8] >> 4) > 2)
                throw ReadError({Status::unsupported, position, "AC-3 interleaving requires 48, 96 or 192 kHz TrueHD"});
            earliest_ -= au_ticks;
            latest_ -= au_ticks;
        }
        return {offset, au};
    }

    bool interleaved() const { return companion_.has_value(); }
    std::uint64_t companion_frames() const { return companion_frames_; }
    std::uint64_t companion_bytes() const { return companion_bytes_; }

    static bool recognizes(auto& peek) {
        TruehdFraming framing;
        const auto offset = framing.start(peek);
        const auto bytes = peek(offset + 8);
        return framing.interleaved() || (bytes.size() >= offset && has_major_sync(bytes.subspan(offset)));
    }
};

class TruehdRawInput {
    using Bytes = std::span<const std::uint8_t>;
    std::optional<std::size_t> prefix_;
    std::array<std::uint8_t, 16384> buffer_;
    TruehdFraming framing_;
    std::uint64_t position_{};

    struct Lookahead {
        std::istream& file;
        std::span<std::uint8_t> buffer;
        std::size_t have{};

        Bytes operator()(std::size_t size) {
            if (have < size) {
                file.read(reinterpret_cast<char*>(buffer.data() + have), static_cast<std::streamsize>(size - have));
                if (file.bad()) throw std::runtime_error("FBA read error");
                have += static_cast<std::size_t>(file.gcount());
            }
            return buffer.first(have);
        }
    };

public:
    static bool recognizes(std::istream& file) {
        // AC-3 at 48 kHz is at most 640 kb/s x 32 ms = 2560 bytes.
        std::array<std::uint8_t, 2560 + 8> first;
        Lookahead peek{file, first};
        return TruehdFraming::recognizes(peek);
    }

    // Container replay uses the same storage instead of reading a raw file.
    std::span<std::uint8_t> writable() {
        return std::span(buffer_).subspan(prefix_.value_or(0));
    }

    // Preserve the timestamp at the front of the buffer. The decoder and
    // its index see only elementary AU bytes, even on non-seekable input.
    Bytes next(std::istream& file) {
        Lookahead peek{file, writable()};
        std::size_t skip{};
        if (!prefix_) {
            skip = framing_.start(peek);
            if (peek.have < skip) throw std::runtime_error("TrueHD AU at byte 0: short_timestamp");
            prefix_ = skip;
        }
        if (!framing_.interleaved()) return peek(peek.buffer.size()).subspan(skip);
        if (peek(7).empty()) return {};
        const auto unit = framing_.unit(position_, peek);
        position_ += unit.companion_bytes + unit.audio.size();
        return unit.audio;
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
    std::uint64_t companion_frames() const { return framing_.companion_frames(); }
    std::uint64_t companion_bytes() const { return framing_.companion_bytes(); }
};

} // namespace cli
