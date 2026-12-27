// SPDX-License-Identifier: Apache-2.0
#include <ooa/dts_uhd_directory.hpp>

#include "uhd_framer.hpp"
#include "xll.hpp"

#include <algorithm>
#include <bit>
#include <utility>

namespace ooa {
namespace {

using Bytes = std::span<const std::uint8_t>;
using Status = DtsProbeStatus;
using dts::variable;
constexpr std::string_view short_ftoc = "short_dts_uhd_ftoc";

// ETSI TS 103 491 V1.2.1 Tables 6-12 to 6-14.
std::string_view sync_fields(BitReader& bits, DtsUhdDirectory& frame) noexcept {
    std::uint64_t short_version, version;
    if (!bits.read(1, short_version) || !bits.read(short_version ? 6 : 12, version))
        return short_ftoc;
    if (version >> (short_version ? 3 : 6)) return "unsupported_dts_uhd_version";

    constexpr unsigned durations[] = {512, 480, 384};
    constexpr unsigned rates[] = {32000, 44100, 48000};
    std::uint64_t base, periods, clock, shift, limits;
    if (!bits.read(2, base) || !bits.read(3, periods) || !bits.read(2, clock) ||
        !dts::read_time_code(bits, frame.time_code) ||
        !bits.read(2, shift) || !bits.skip(1) || !bits.read(1, limits)) return short_ftoc;
    if (base == 3 || clock == 3) return "invalid_dts_uhd_timing";
    frame.clock_rate = rates[clock];
    frame.frame_duration = durations[base] * static_cast<unsigned>(periods + 1);
    frame.sample_rate = frame.clock_rate << shift;
    frame.interactive_limits = limits != 0;

    return {};
}

// Tables 6-15 to 6-17. Read every dependency in increasing wire index,
// first the list flags for this presentation, then the lists themselves.
std::string_view read_presentations(BitReader& bits, DtsUhdDirectory& frame) {
    if (frame.sync_frame) {
        const auto count = variable(bits, {0, 2, 4, 5});
        if (!count) return short_ftoc;
        if (*count >= 32) return "invalid_dts_uhd_presentation_count";
        frame.presentations.resize(*count + 1);
    }
    for (unsigned i = 0; i < frame.presentations.size(); ++i) {
        auto& presentation = frame.presentations[i];
        if (frame.sync_frame) {
            std::uint64_t selectable, dependencies;
            if (!bits.read(1, selectable)) return short_ftoc;
            presentation.selectable = selectable != 0;
            if (!selectable) continue;
            if (!bits.read(i, dependencies)) return short_ftoc;
            presentation.dependencies = static_cast<std::uint32_t>(dependencies);
            for (auto mask = presentation.dependencies; mask; mask &= mask - 1) {
                std::uint64_t present;
                if (!bits.read(1, present)) return short_ftoc;
                if (present) presentation.explicit_lists |= 1u << std::countr_zero(mask);
            }
        }
        for (auto mask = presentation.explicit_lists; mask; mask &= mask - 1) {
            if (!frame.sync_frame) {
                std::uint64_t update;
                if (!bits.read(1, update)) return short_ftoc;
                if (!update) continue;
            }
            const auto objects = variable(bits, {4, 8, 16, 32});
            if (!objects) return "invalid_dts_uhd_explicit_object_list";
            presentation.object_masks[std::countr_zero(mask)] = *objects;
        }
    }
    return {};
}

// TS 103 491 Table 6-26. Only the enable bit is inherited.
std::string_view read_pbr(BitReader& bits, DtsUhdPbr& pbr) {
    std::uint64_t code, size, marker;
    if (!bits.read(2, code)) return short_ftoc;
    const auto width = 9 + 3 * static_cast<unsigned>(code);
    if (!bits.read(width, size) || !bits.read(1, marker)) return short_ftoc;
    pbr.payload_bytes = static_cast<unsigned>(size + 1);
    pbr.sync_present = marker != 0;
    if (marker) {
        std::uint64_t capacity, delay, offset;
        if (!bits.read(2, capacity) || !bits.read(8, delay) || !bits.read(width - 2, offset)) return short_ftoc;
        pbr.buffer_bytes = static_cast<unsigned>(capacity + 1) * 65536;
        pbr.initial_delay_frames = static_cast<unsigned>(delay);
        pbr.sync_offset_bytes = static_cast<unsigned>(offset) * 4;
        if (pbr.sync_offset_bytes + 4 > pbr.payload_bytes) return "invalid_dts_uhd_pbr_offset";
        if (pbr.buffer_bytes != 131072) return "unsupported_dts_uhd_pbr_capacity";
    }
    return {};
}

// TS 103 491 §6.4.16. During initial delay all incoming bytes stay
// buffered. Once running, remove this AU's logical audio before testing
// the capacity. Both sizes are known when the FTOC is complete.
std::string_view pbr_size(std::size_t available, unsigned capacity, unsigned delay, unsigned logical) {
    if (!delay) {
        if (!logical || available < logical) return "truncated_dts_uhd_pbr_audio";
        available -= logical;
    }
    if (available > capacity) return "dts_uhd_pbr_capacity";
    return {};
}

// TS 103 491 Table 4-2 and §6.4.6.9, TS 102 114 §8.3.1. Match the
// protected common header to the directory at its presentation time.
void check_due(const dts::UhdPbrDue& due, const DtsXllFrame& header, std::size_t header_bytes) {
    if (header.byte_count != due.bytes || header.channel_sets != due.channel_sets)
        throw std::string_view("invalid_dts_uhd_xll_extent");
    if (header_bytes != due.header_bytes) throw std::string_view("invalid_dts_uhd_xll_header_size");
    if (header.samples_per_segment > due.max_segment_samples ||
        header.segments * header.samples_per_segment != due.samples_per_band)
        throw std::string_view("invalid_dts_uhd_xll_duration");
}

} // namespace

// TS 103 491 Table 4-2 and TS 102 114 Tables 8-4/5. Equal segment
// counts do not distinguish a 44.1 kHz set from one at 48 kHz.
std::string_view dts::UhdSetClocks::check(Bytes queued, Bytes incoming) noexcept try {
    const auto available = queued.size() + incoming.size();
    const auto byte = [&](unsigned i) { return i < queued.size() ? queued[i] : incoming[i - queued.size()]; };
    while (next < chunks.size()) {
        auto& chunk = chunks[next];
        const auto pos = chunk.offset;
        if (pos + 2 > chunk.end) return "invalid_dts_xll_set_size";
        if (pos + 2 > available) break;
        const std::array prefix{byte(pos), byte(pos + 1)};
        const auto size = xll::set_header_size(prefix);
        if (pos + size > chunk.end) return "invalid_dts_xll_set_size";
        if (pos + size > available) break;
        // Join only a subheader that straddles the physical AU boundary.
        std::array<std::uint8_t, 1u << 10> joined;
        Bytes header;
        if (pos >= queued.size()) header = incoming.subspan(pos - queued.size(), size);
        else if (pos + size <= queued.size()) header = queued.subspan(pos, size);
        else {
            const auto tail = queued.subspan(pos);
            const auto out = std::ranges::copy(tail, joined.begin()).out;
            std::ranges::copy(incoming.first(size - tail.size()), out);
            header = Bytes(joined).first(size);
        }
        if (xll::read_set_header(header, true).rate != rate) return "invalid_dts_uhd_xll_set_rate";
        chunk.offset += size;
        if (!--chunk.sets) ++next;
    }
    return {};
} catch (std::string_view error) {
    return error;
}

std::string_view dts::UhdExtent::check_headers(Bytes bytes) noexcept try {
    while (checked < metadata.size()) {
        const auto [offset, size] = metadata[checked];
        if (bytes.size() < offset + size) break;
        if (!valid_crc(bytes.subspan(offset, size))) return "dts_uhd_metadata_crc";
        verified_prefix = offset + size;
        ++checked;
    }
    if (direct_xll && bytes.size() >= direct_xll + xll_due.header_bytes) {
        const auto chunk = bytes.subspan(direct_xll, xll_due.header_bytes);
        std::size_t size{};
        const auto header = xll::read_uhd_header(chunk, false, &size);
        if (!header) return "invalid_dts_uhd_xll_header_size";
        check_due(xll_due, *header, size);
        verified_prefix = direct_xll + size;
        direct_xll = 0;
    }
    return {};
} catch (std::string_view error) {
    return error;
}

dts::UhdExtent dts::UhdFramer::inspect_extent(Bytes bytes) const {
    BitReader bits(bytes);
    const auto ftoc = read_ftoc(bytes, bits, mix_, mix_.has_value());
    if (!ftoc.error.empty() || ftoc.required) return {ftoc.error, ftoc.required};
    const auto directory = bytes.first(ftoc.size);
    // The full-channel probe accepts exactly one 1024-sample ACE
    // frame at the base rate (§9.4.1). General mixes signal their own
    // duration at each sync, even when the waveform rate stays fixed.
    if (ftoc.mix == UhdMix::full_channel) {
        auto probe = ace_;
        const auto r = probe.probe_frame(directory);
        return {r.error, 0, r.required_bytes ? r.required_bytes : r.consumed_bytes, 1024};
    }
    auto probe = ftoc.sync ? DtsUhdDirectoryProbe{} : general_;
    UhdExtent extent;
    const auto r = probe.inspect(directory, false, &extent);
    extent.error = r.error;
    extent.frame_bytes = r.required_bytes ? r.required_bytes : r.consumed_bytes;
    extent.clock_start = extent.direct_xll;
    // A sync directory also describes how a new receiver would start.
    // Keep the live queue and countdown until a real loss of lock.
    if (extent.error.empty() && extent.pbr_start) {
        if (const auto& held = general_.pbr_; held && held->capacity) {
            const auto available = held->bytes.size() + extent.frame_bytes - extent.pbr_start;
            extent.error = pbr_size(available, held->capacity, held->delay, extent.xll_due.bytes);
            if (held->delay) extent.xll_due = {};
            else {
                extent.clock_start = extent.pbr_start;
                extent.use_queue = true;
            }
        } else if (extent.pbr_sync) {
            extent.error = pbr_size(extent.frame_bytes - extent.pbr_sync, extent.pbr_capacity,
                                    extent.pbr_delay, extent.xll_due.bytes);
            if (extent.pbr_delay) extent.xll_due = {};
            else extent.clock_start = extent.pbr_sync;
        }
    }
    return extent;
}

std::string_view dts::UhdFramer::check_set_clocks(UhdExtent& extent, Bytes bytes) const noexcept {
    if (!extent.clock_start) return {};
    // A queued subheader can already prove the mismatch at the FTOC,
    // before any of this AU's metadata or new audio has arrived.
    const Bytes queued = extent.use_queue ? Bytes(general_.pbr_->bytes) : Bytes{};
    return extent.clocks.check(queued, bytes.subspan(std::min(bytes.size(), extent.clock_start)));
}

// The carrier may stop inside a long burst. Check just the exposed
// common headers, without advancing the PBR queue or its initial delay.
std::string_view dts::UhdFramer::check_pbr_header(UhdExtent& extent, Bytes bytes) const noexcept try {
    if (!extent.xll_required || bytes.size() < extent.xll_required) return {};
    // Only the oldest XLL frame pays this AU's logical audio. Later
    // headers may belong to AUs with different sizes and durations.
    std::size_t need{};
    const auto read = [&](Bytes data) {
        const auto header = xll::read_uhd_header(data, false, &need);
        if (header && extent.xll_due.bytes) {
            check_due(extent.xll_due, *header, need);
            extent.xll_due = {};
        }
        return header;
    };
    if (extent.pbr_start && general_.pbr_ && general_.pbr_->capacity) {
        const auto& pbr = *general_.pbr_;
        if (pbr.partial && extent.xll_due.bytes) read(pbr.bytes);
        const auto tail = Bytes(pbr.bytes).subspan(pbr.partial);
        std::uint64_t next = extent.pbr_start;
        if (!tail.empty()) {
            std::array<std::uint8_t, xll::max_uhd_header> joined;
            auto prefix = tail;
            if (tail.size() < joined.size() && bytes.size() > extent.pbr_start) {
                const auto size = std::min(bytes.size() - extent.pbr_start, joined.size() - tail.size());
                auto out = std::ranges::copy(tail, joined.begin()).out;
                std::ranges::copy(bytes.subspan(extent.pbr_start, size), out);
                prefix = Bytes(joined).first(tail.size() + size);
            }
            const auto header = read(prefix);
            if (!header) {
                extent.xll_required = extent.pbr_start + need - tail.size();
                return {};
            }
            next += header->byte_count - tail.size();
        }
        // supply() expects a marker only when the new payload carries
        // all four sync bytes. A partial old frame shifts that position.
        if (extent.pbr_sync != (next + 4 <= extent.frame_bytes ? next : 0))
            return "invalid_dts_uhd_pbr_offset";
        extent.pbr_start = 0;
    }
    // The directory marks only the first new XLL frame. Follow each
    // protected length as in supply(), retaining the next header offset
    // across carrier fragments. Residual bytes remain opaque.
    while (extent.pbr_sync) {
        const auto available = bytes.subspan(std::min(bytes.size(), extent.pbr_sync));
        const auto header = read(available);
        if (!header) {
            extent.xll_required = extent.pbr_sync + need;
            return {};
        }
        if (header->byte_count >= extent.frame_bytes - extent.pbr_sync) break;
        extent.pbr_sync += static_cast<std::size_t>(header->byte_count);
    }
    extent.xll_required = 0;
    return {};
} catch (std::string_view error) {
    return error;
}

// Physical payloads run ahead of the audio clock. The current directory
// describes the logical bytes due at this tick, not the incoming split.
std::string_view DtsUhdDirectoryProbe::PbrBuffer::supply(DtsUhdDirectory& frame, Bytes payload,
                                                        const dts::UhdPbrDue& logical) try {
    auto& pbr = *frame.pbr;
    unsigned offset = pbr.sync_offset_bytes;
    if (!capacity) {
        if (!pbr.sync_present) {
            pbr.muted = true;
            return {};
        }
        // Cold start may land in the tail of a previous XLL frame.
        capacity = pbr.buffer_bytes;
        delay = pbr.initial_delay_frames;
        payload = payload.subspan(offset);
        offset = 0;
    }
    pbr.buffer_bytes = capacity;
    pbr.muted = delay != 0;
    const auto before = bytes.size();
    const auto total = before + payload.size();
    if (const auto error = pbr_size(total, capacity, delay, logical.bytes); !error.empty()) return error;

    // Follow CRC-protected frame lengths. An in-band sync pattern in
    // residual data must never relocate the start of a frame.
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    const Bytes queued(bytes);
    auto first = total;
    while (partial < total) {
        const auto rest = queued.subspan(partial);
        if (partial >= before && first == total && rest.size() >= 4) first = partial;
        const auto header = dts::xll::read_uhd_header(rest, false);
        if (!header || header->byte_count > rest.size()) break;
        partial += static_cast<std::size_t>(header->byte_count);
    }
    if (first != (pbr.sync_present ? before + offset : total)) return "invalid_dts_uhd_pbr_offset";
    if (delay) {
        --delay;
    } else {
        std::size_t header_bytes{};
        const auto header = dts::xll::read_uhd_header(queued, false, &header_bytes);
        if (!header) return "truncated_dts_uhd_pbr_audio";
        check_due(logical, *header, header_bytes);
        const auto end = bytes.begin() + logical.bytes;
        frame.recovered_audio = std::make_shared<const std::vector<std::uint8_t>>(bytes.begin(), end);
        bytes.erase(bytes.begin(), end);
        partial -= logical.bytes;
        playing = true;
    }
    pbr.buffered_bytes = static_cast<unsigned>(bytes.size());
    return {};
} catch (std::string_view error) {
    return error;
}

DtsUhdDirectoryResult DtsUhdDirectoryProbe::probe_frame(Bytes bytes, bool at_end) {
    return inspect(bytes, at_end, nullptr);
}

DtsUhdDirectoryResult DtsUhdDirectoryProbe::inspect(Bytes bytes, bool at_end, dts::UhdExtent* extent,
                                                    std::size_t verified_prefix) {
    const auto invalid = [&](std::string_view error) {
        reset();
        return DtsUhdDirectoryResult{Status::error, 0, 0, error};
    };
    const auto incomplete = [&](std::size_t required) {
        if (at_end) return invalid("truncated_dts_uhd_frame");
        return DtsUhdDirectoryResult{Status::need_more, 0, required};
    };
    if (at_end && bytes.empty()) {
        if (waiting_for_xll()) return invalid("truncated_dts_uhd_initial_delay");
        reset();
        return {Status::end};
    }

    BitReader bits(bytes);
    const auto ftoc = dts::read_ftoc(bytes, bits, dts::UhdMix::general, sample_rate_ != 0);
    if (ftoc.required) return incomplete(ftoc.required);
    if (!ftoc.error.empty()) return invalid(ftoc.error);
    DtsUhdDirectory frame;
    frame.sync_frame = ftoc.sync;
    frame.ftoc_bytes = frame.frame_bytes = ftoc.size;
    if (ftoc.sync) {
        if (auto error = sync_fields(bits, frame); !error.empty()) return invalid(error);
        if (sample_rate_ && sample_rate_ != frame.sample_rate)
            return invalid("dts_uhd_sample_rate_change");
    } else {
        frame.clock_rate = clock_rate_;
        frame.frame_duration = frame_duration_;
        frame.sample_rate = sample_rate_;
        frame.interactive_limits = interactive_limits_;
        frame.presentations = presentations_;
    }
    if (auto error = read_presentations(bits, frame); !error.empty()) return invalid(error);
    frame.samples = frame.frame_duration * (frame.sample_rate / frame.clock_rate);
    if (extent) extent->ticks = frame.frame_duration;

    // Table 6-20. Both lists have up to 255 entries of at most 65535 bytes.
    // Finish counting the whole frame even if the supplied prefix ends early.
    const auto payload = [&](unsigned size) -> Bytes {
        const auto offset = frame.frame_bytes;
        frame.frame_bytes += size;
        if (frame.frame_bytes > bytes.size()) return {};
        return bytes.subspan(offset, size);
    };
    const auto md_count = variable(bits, {2, 4, 6, 8});
    if (!md_count) return invalid(short_ftoc);
    if (*md_count > 255) return invalid("invalid_dts_uhd_metadata_count");
    if (!extent) frame.metadata.reserve(*md_count);
    for (unsigned n = 0; n < *md_count; ++n) {
        const auto size = variable(bits, {6, 9, 12, 15});
        std::uint64_t crc;
        if (!size || !bits.read(1, crc)) return invalid(short_ftoc);
        const unsigned trailer = crc ? 2 : 0;
        if (*size <= trailer || *size > 32767) return invalid("invalid_dts_uhd_metadata_size");
        const auto offset = frame.frame_bytes;
        const auto data = payload(*size);
        if (data.empty()) {
            if (extent && crc) extent->metadata.push_back({offset, *size});
            continue;
        }
        if (crc && frame.frame_bytes > verified_prefix && !dts::valid_crc(data))
            return invalid("dts_uhd_metadata_crc");
        if (!extent) frame.metadata.push_back({data.first(*size - trailer), crc != 0});
    }

    const auto ac_count = variable(bits, {2, 4, 6, 8});
    if (!ac_count) return invalid(short_ftoc);
    if (*ac_count > 255) return invalid("invalid_dts_uhd_audio_count");
    frame.audio.reserve(*ac_count);
    std::array<std::uint16_t, 255> lengths;
    dts::UhdPbrDue logical;
    bool only_xll = true;
    decltype(audio_ids_) current{};
    for (unsigned n = 0; n < *ac_count; ++n) {
        const auto index = variable(bits, {2, 4, 6, 8});
        if (!index) return invalid(short_ftoc);
        if (*index > 255 || current[*index]) return invalid("invalid_dts_uhd_audio_index");
        std::uint64_t explicit_id = 1;
        if (!ftoc.sync && !bits.read(1, explicit_id)) return invalid(short_ftoc);
        if (explicit_id) {
            const auto id = variable(bits, {2, 4, 6, 8});
            if (!id) return invalid(short_ftoc);
            if (*id > 255) return invalid("invalid_dts_uhd_audio_id");
            current[*index] = static_cast<std::uint8_t>(*id);
        } else {
            if (!audio_ids_[*index]) return invalid("missing_dts_uhd_audio_id");
            current[*index] = audio_ids_[*index];
        }
        const auto id = *current[*index];
        unsigned size = 0; // A NULL audio chunk has no length field.
        if (id != 0) {
            const auto length = variable(bits, {9, 11, 13, 16});
            if (!length) return invalid(short_ftoc);
            if (*length == 0 || *length > 65535) return invalid("invalid_dts_uhd_audio_size");
            size = *length;
        }
        lengths[n] = static_cast<std::uint16_t>(size);
        // Only a 0x40 at logical byte zero can bound the common header.
        // NULL slots have zero length and carry no channel sets.
        if (id == 0x40) logical.header_bytes = logical.bytes ? 0 : size;
        else if (id == 0x41) ++logical.channel_sets;
        else if (id == 0x42) logical.channel_sets += 2;
        else if (id) only_xll = false;
        logical.bytes += size;
        frame.audio.push_back({*index, id, {}});
    }
    std::uint64_t smoothing = pbr_.has_value();
    if (ftoc.sync && !bits.read(1, smoothing)) return invalid(short_ftoc);
    // Type IV also carries a complete, unsmoothed XLL frame. The
    // directory-only API leaves ordinary payloads to the chunk decoder.
    const bool check_sets = extent && only_xll && logical.header_bytes && logical.channel_sets;
    const bool direct = check_sets && !smoothing;
    if (check_sets && extent->clocks.chunks.empty()) {
        auto& clocks = extent->clocks;
        clocks.rate = frame.sample_rate;
        clocks.chunks.reserve(logical.channel_sets);
        unsigned pos = logical.header_bytes;
        for (unsigned i = 0; i < frame.audio.size(); ++i) {
            const auto id = frame.audio[i].id;
            if (id != 0x41 && id != 0x42) continue;
            clocks.chunks.push_back({pos, pos + lengths[i], id == 0x42 ? 2u : 1u});
            pos += lengths[i];
        }
    }
    if (smoothing || direct) {
        const auto bands = frame.sample_rate <= 96000 ? 1u : frame.sample_rate <= 192000 ? 2u : 4u;
        logical.samples_per_band = frame.samples / bands;
        logical.max_segment_samples = frame.sample_rate <= 48000 ? 256 : 512;
    }
    if (smoothing) {
        if (auto error = read_pbr(bits, frame.pbr.emplace()); !error.empty()) return invalid(error);
        // §6.4.16.7: DWORD offsets originate at the first aligned byte
        // after metadata, not necessarily at the metadata end.
        frame.frame_bytes = (frame.frame_bytes + 3) & ~std::size_t{3};
        if (extent) {
            extent->xll_required = ftoc.size;
            extent->pbr_start = frame.frame_bytes;
            extent->xll_due = logical;
            extent->pbr_capacity = frame.pbr->buffer_bytes;
            extent->pbr_delay = frame.pbr->initial_delay_frames;
            if (frame.pbr->sync_present)
                extent->pbr_sync = frame.frame_bytes + frame.pbr->sync_offset_bytes;
        }
    } else if (direct && frame.frame_bytes + logical.header_bytes > verified_prefix) {
        if (logical.header_bytes > dts::xll::max_uhd_header)
            return invalid("invalid_dts_uhd_xll_header_size");
        extent->direct_xll = frame.frame_bytes;
        extent->xll_due = logical;
        if (const auto error = extent->check_headers(bytes); !error.empty()) return invalid(error);
    }
    auto audio = payload(smoothing ? frame.pbr->payload_bytes : logical.bytes);
    if (bytes.size() < frame.frame_bytes) return incomplete(frame.frame_bytes);

    // A need_more retry must not advance the buffer or the delay.
    if (smoothing) {
        if (!pbr_) pbr_.emplace();
        if (auto error = pbr_->supply(frame, audio, logical); !error.empty()) return invalid(error);
        if (frame.recovered_audio) audio = *frame.recovered_audio;
    } else {
        pbr_.reset();
    }
    if (!waiting_for_xll()) {
        if (check_sets) {
            if (auto error = extent->clocks.check({}, audio); !error.empty()) return invalid(error);
        }
        for (unsigned i = 0; i < frame.audio.size(); ++i) {
            frame.audio[i].bytes = audio.first(lengths[i]);
            audio = audio.subspan(lengths[i]);
        }
    }

    // Commit presentation updates and audio IDs together after every
    // chunk has arrived and all signalled checksums have passed.
    presentations_ = frame.presentations;
    audio_ids_ = current;
    clock_rate_ = frame.clock_rate;
    frame_duration_ = frame.frame_duration;
    sample_rate_ = frame.sample_rate;
    interactive_limits_ = frame.interactive_limits;
    return {Status::frame_ready, frame.frame_bytes, 0, {}, std::move(frame)};
}

} // namespace ooa
