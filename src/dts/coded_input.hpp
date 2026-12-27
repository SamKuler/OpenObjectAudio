// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../container/reader.hpp"
#include "hd_file.hpp"
#include "hd_layout.hpp"
#include "uhd_mp4.hpp"

#include <filesystem>
#include <type_traits>

namespace ooa::dts {

// Preserve lookahead across elementary units, reading one chunk or demuxed
// packet at a time. Raw inputs use file offsets, demuxed packets use
// the selected elementary stream's byte offsets.
class CodedInput {
protected:
    using Bytes = std::span<const std::uint8_t>;
    std::ifstream file_;
    std::optional<Mp4Track> uhd_track_;
    std::size_t uhd_next_{};

private:
    using Kind = FileError::Kind;
    std::optional<HdFile> hd_file_;
    unsigned hd_units_left_{};
    std::optional<container::Reader> reader_;
    const container::AudioTrack* track_{};
    std::size_t next_{};
    bool end_{};
    std::vector<std::uint8_t> buffer_;
    std::size_t first_{};

protected:
    CodedInput() = default;
    // Reader borrows this object's file stream.
    CodedInput(const CodedInput&) = delete;

    void open_track(const std::filesystem::path& path, unsigned stream, container::Codec codec) {
        // The coded stream retains pre-roll and samples outside presentation edits.
        file_.open(path, std::ios::binary | std::ios::ate);
        const auto size = file_.tellg();
        if (size < 0) throw std::runtime_error("cannot open input");
        reader_.emplace(file_, static_cast<std::uint64_t>(size));
        try {
            track_ = &reader_->select(stream, {codec});
        } catch (const container::ReadError&) {
            throw;
        } catch (const std::runtime_error& error) {
            throw FileError({}, error.what(), Kind::unsupported);
        }
    }

    void open_raw(const std::filesystem::path& path, bool dts) {
        file_.open(path, std::ios::binary);
        if (!file_) throw std::runtime_error("cannot open input");
        if (!dts) return;
        // The chunk directory needs seeks. Pipes carry raw AUs.
        if (file_.tellg() < 0) file_.clear();
        else if (const auto hd = read_hd_file(file_)) {
            offset = hd->offset;
            hd_file_ = hd;
            hd_units_left_ = hd->units;
        }
    }

public:
    std::uint64_t offset{};

    explicit CodedInput(const std::filesystem::path& path, std::optional<unsigned> stream = {}) {
        if (stream) open_track(path, *stream, container::Codec::dts);
        else open_raw(path, true);
    }
    // An AU may span packet boundaries or share a packet with its
    // successor. Track consumed bytes independently of parser read-ahead.
    struct MatroskaMap {
        const container::AudioTrack& track;
        std::uint64_t timestamp_scale_ns;
        std::size_t index{}, within{};

        void consume(std::size_t bytes, auto emit) {
            const auto prefix = track.packet_prefix.size();
            while (bytes) {
                const auto& packet = track.packets[index];
                const auto end = prefix + packet.size;
                const auto count = std::min(bytes, (within < prefix ? prefix : end) - within);
                const auto pos = within < prefix ? track.packet_prefix_offset + within : packet.offset + (within - prefix);
                // The first byte of the first lace owns both PTS and padding.
                emit(pos, count, !within && !packet.lace_index ? &packet : nullptr);
                bytes -= count;
                within += count;
                if (within == end) {
                    within = 0;
                    ++index;
                }
            }
        }
    };

    std::optional<MatroskaMap> matroska_map() const {
        if (!track_ || !reader_->file->timestamp_scale_ns) return {};
        return MatroskaMap{*track_, reader_->file->timestamp_scale_ns};
    }

    bool eof() const { return end_; }
    Bytes view() const { return Bytes(buffer_).subspan(first_); }
    void advance(std::size_t count) {
        offset += count;
        first_ += count;
        if (hd_file_) --hd_units_left_;
    }
    void read() {
        buffer_.erase(buffer_.begin(), buffer_.begin() + first_);
        first_ = 0;
        if (uhd_track_) {
            end_ = uhd_next_ == uhd_track_->samples.size();
            if (end_) return;
            const auto& sample = uhd_track_->samples[uhd_next_++];
            buffer_.resize(sample.size);
            file_.seekg(static_cast<std::streamoff>(sample.offset));
            if (!file_.read(reinterpret_cast<char*>(buffer_.data()), sample.size))
                throw FileError(sample.offset, "cannot read DTS-UHD sample", Kind::io);
            return;
        }
        if (track_) {
            end_ = next_ == track_->packets.size();
            if (!end_) reader_->packet(*track_, track_->packets[next_++], buffer_, true);
            return;
        }
        const auto n = buffer_.size();
        const auto start = offset + n;
        std::size_t chunk = 32768;
        if (hd_file_) chunk = std::min<std::uint64_t>(chunk, hd_file_->offset + hd_file_->size - start);
        buffer_.resize(n + chunk);
        file_.read(reinterpret_cast<char*>(buffer_.data() + n), chunk);
        const auto got = static_cast<std::size_t>(file_.gcount());
        if (file_.bad() || (file_.fail() && !file_.eof())) throw FileError(start, "read failed", Kind::io);
        if (hd_file_ && got != chunk) throw FileError(start + got, "truncated DTS-HD STRMDATA", Kind::truncated);
        end_ = file_.eof() || (hd_file_ && hd_file_->offset + hd_file_->size == start + got);
        buffer_.resize(n + got);
    }
    Bytes peek(std::size_t count) {
        while (view().size() < count && !eof()) read();
        return view();
    }
    bool next() {
        const bool available = !peek(1).empty();
        // Count coded AUs including preroll, independently of PCM grouping.
        if (hd_file_ && available != (hd_units_left_ != 0))
            throw FileError(offset, "DTS-HD access unit count disagrees with AUPR-HDR");
        if (!available && !offset) throw FileError(0, "empty input", Kind::truncated);
        return available;
    }

    // Called at a nonempty unit boundary. Incomplete units at EOF fail in the probe.
    template<class Probe>
    auto parse(Probe probe) {
        for (;;) {
            if (hd_units_left_ == 1 && eof())
                buffer_.resize(first_ + hd_file_payload(view()).size());
            auto result = probe(view(), eof());
            if (!result.error.empty()) {
                std::size_t position = 0;
                if constexpr (requires { result.byte_offset; }) position = result.byte_offset;
                throw FileError(offset + position, result.error, framing_kind(result.error));
            }
            if (result.consumed_bytes) {
                if constexpr (std::is_same_v<decltype(result), DtsAccessUnitResult>) {
                    if (hd_file_) {
                        const auto error = hd_file_unit_error(*hd_file_, result);
                        if (!error.empty()) throw FileError(offset, error);
                    }
                }
                return result;
            }
            read();
        }
    }
    // Core-only files have programme 0, but no ExSS directory for the
    // elementary decoder. Probe the AU without advancing the input cursor.
    std::optional<unsigned> core_selection(std::optional<unsigned> id) {
        if (hd_file_ && hd_file_->count == 1 && id == 0 && next()) {
            const auto first = parse([](Bytes bytes, bool end) { return inspect_exss_chain(bytes, end); });
            if (!first.has_hd()) return {};
        }
        return id;
    }
};

} // namespace ooa::dts
