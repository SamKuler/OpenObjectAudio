// SPDX-License-Identifier: Apache-2.0
#include <ooa/transport.h>

#include <ooa/dts_hd_burst.hpp>
#include <ooa/truehd_mat.hpp>
#include "inspect_bursts.hpp"
#include "dts_compatible.hpp"
#include "dts_iv.hpp"
#include "dts_uhd_burst.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
enum class State { open, finished, failed };
static_assert(std::atomic<State>::is_always_lock_free && std::atomic<std::uint32_t>::is_always_lock_free);

std::uint32_t evidence(const ooa::Iec61937Result& packed) noexcept {
    std::uint32_t flags{};
    if (packed.eac3_type_a) flags |= OOA_TRANSPORT_EAC3_TYPE_A;
    if (packed.eac3_joc_aux) flags |= OOA_TRANSPORT_EAC3_JOC_AUX;
    return flags;
}

struct Programme {
    std::uint32_t rate{}, channels{}, flags{};
    std::uint16_t eac3_channel_map{};
};

// One extra slot distinguishes full from empty. The producer moves complete
// periods into free slots and reclaims their buffers on reuse. The consumer
// never destroys a vector, even when a read crosses a period boundary.
class OutputQueue {
    struct Period {
        ooa::Iec61937Burst burst;
        Programme source;
    };
    std::vector<Period> slots_;
    std::atomic<std::uint32_t> write_{}, read_{};
    std::uint32_t offset_{}; // Bytes consumed in the current slot.
    std::uint64_t frames_{};

    std::uint32_t next(std::uint32_t i) const noexcept { return i + 1 == slots_.size() ? 0 : i + 1; }

public:
    explicit OutputQueue(std::uint16_t periods) : slots_(periods + 1u) {}

    void reset() noexcept {
        write_ = 0;
        read_ = 0;
        offset_ = 0;
        frames_ = 0;
    }

    bool fits(unsigned periods) const noexcept {
        const auto read = read_.load(std::memory_order_acquire);
        const auto write = write_.load(std::memory_order_relaxed);
        const auto distance = read > write ? read - write : slots_.size() - write + read;
        return periods < distance;
    }

    void publish(std::span<ooa::Iec61937Burst> bursts, Programme source) noexcept {
        auto pos = write_.load(std::memory_order_relaxed);
        for (auto& burst : bursts) {
            slots_[pos] = {std::move(burst), source};
            pos = next(pos);
        }
        write_.store(pos, std::memory_order_release);
    }

    ooa_transport_status peek(bool finished, ooa_transport_period_info& out) const noexcept {
        const auto pos = read_.load(std::memory_order_relaxed);
        if (pos == write_.load(std::memory_order_acquire))
            return finished ? OOA_TRANSPORT_END : OOA_TRANSPORT_NEED_INPUT;
        const auto& period = slots_[pos];
        const auto& b = period.burst;
        out.period = {frames_, b.carrier_rate_hz, period.source.rate, period.source.channels,
                      b.carrier_channels, b.carrier_frames, b.pc, b.pd};
        out.flags = period.source.flags;
        out.eac3_channel_map = period.source.eac3_channel_map;
        return OOA_TRANSPORT_OK;
    }

    ooa_transport_status read(std::uint8_t* dst, std::uint32_t capacity, bool finished,
                              ooa_transport_delivery& out) noexcept {
        auto pos = read_.load(std::memory_order_relaxed);
        const auto end = write_.load(std::memory_order_acquire);
        if (pos == end) return finished ? OOA_TRANSPORT_END : OOA_TRANSPORT_NEED_INPUT;
        const auto& first = slots_[pos].burst;
        const auto stride = 2u * first.carrier_channels;
        capacity -= capacity % stride;
        if (!capacity) return OOA_TRANSPORT_INVALID_ARGUMENT;
        out.first_carrier_frame = frames_;
        out.carrier_channels = first.carrier_channels;
        out.carrier_rate_hz = first.carrier_rate_hz;
        while (pos != end && out.byte_count < capacity) {
            const auto& bytes = slots_[pos].burst.bytes;
            const auto count = std::min(capacity - out.byte_count, static_cast<std::uint32_t>(bytes.size()) - offset_);
            std::memcpy(dst + out.byte_count, bytes.data() + offset_, count);
            out.byte_count += count;
            offset_ += count;
            if (offset_ == bytes.size()) {
                offset_ = 0;
                pos = next(pos);
            }
        }
        out.carrier_frames = out.byte_count / stride;
        frames_ += out.carrier_frames;
        read_.store(pos, std::memory_order_release);
        return OOA_TRANSPORT_OK;
    }
};
} // namespace

struct ooa_transport {
    struct Uhd {
        ooa::iec::UhdSequence sequence;
        ooa::dts::UhdFramer framer{};
    };
    std::atomic<State> state{State::open};
    decltype(&ooa::pack_iec61937_ac3) pack{};
    std::optional<ooa::DtsHdBurstPacker> hd;
    std::optional<ooa::iec::CompatibleCore> compatible;
    std::optional<Uhd> uhd;
    std::unique_ptr<ooa::TruehdMatPacker> mat;
    std::unique_ptr<OutputQueue> output;
    std::vector<ooa::Iec61937Burst> bursts;
    std::string error;
    std::uint64_t offset{};
    std::uint32_t carrier_rate_hz{};
    std::uint8_t ac3_blocks{};

    unsigned periods_per_push() const noexcept {
        if (uhd) return uhd->sequence.count;
        return mat ? 2u : 1u;
    }
};

struct ooa_transport_receiver {
    enum class Mode { unbound, strict, search, timed };
    struct Periods {
        unsigned type;
        unsigned lanes() const noexcept { return type == OOA_TRANSPORT_IEC_TRUEHD ? 8 : 2; }
        unsigned period_bytes() const noexcept {
            if (type == OOA_TRANSPORT_IEC_AC3) return 1536 * 4;
            if (type == OOA_TRANSPORT_IEC_EAC3) return 6144 * 4;
            return ooa::detail::mat::period;
        }

        std::vector<std::uint8_t> audio;
        std::optional<ooa::iec::MatInspection> mat;
        ooa_transport_period_info info{};
        unsigned units{}, blocks{};
        unsigned pending{}, abandoned{};
        bool stopped{};

        void restart() {
            if (pending) abandoned = std::exchange(pending, 0);
            mat.reset();
            info = {};
            blocks = 0;
        }

        std::string_view decode(ooa::iec::Bytes period, unsigned payload, bool search) {
            using namespace ooa::iec;
            const auto previous = info.period.carrier_rate_hz;
            auto& desc = info.period;
            desc.pc = static_cast<std::uint16_t>(word(period, 4));
            desc.pd = static_cast<std::uint16_t>(word(period, 6));
            desc.carrier_channels = static_cast<std::uint16_t>(lanes());
            desc.carrier_frames = static_cast<std::uint16_t>(period.size() / (2 * lanes()));
            if (type == OOA_TRANSPORT_IEC_TRUEHD) {
                Inspection current;
                if (!mat) mat.emplace(search);
                if (auto reason = mat->push(period, audio, current); !reason.empty()) return reason;
                desc.carrier_rate_hz = current.rate_hz;
                desc.source_rate_hz = current.source_rate_hz;
                units = static_cast<unsigned>(current.access_units);
                pending = mat->pending_bytes();
            } else {
                const auto packed = unpack_frame(period, payload, false, audio);
                if (!packed.error.empty()) return packed.error;
                if (blocks && blocks != packed.blocks_per_syncframe) return "E-AC-3 block count changed";
                blocks = packed.blocks_per_syncframe;
                desc.carrier_rate_hz = packed.burst.carrier_rate_hz;
                desc.source_rate_hz = packed.source_rate_hz;
                desc.source_channels = packed.source_channels;
                info.eac3_channel_map = packed.eac3_channel_map;
                info.flags = evidence(packed);
                units = 1;
            }
            if (previous && previous != desc.carrier_rate_hz) return "carrier rate changed";
            return {};
        }
    };
    std::unique_ptr<Periods> periods;

    struct Capture {
        std::uint64_t next{}, missing{};
        unsigned rate{}, stride{1};
        std::uint64_t start_offset{}; // First byte after the last clock gap.

        bool accepts(const ooa_transport_delivery& b, const Periods* periods) const {
            const auto hz = b.carrier_rate_hz;
            const auto lanes = b.carrier_channels;
            if (periods ? lanes != periods->lanes() : (lanes != 2 && lanes != 8)) return false;
            const bool ac3 = periods && periods->type == OOA_TRANSPORT_IEC_AC3;
            const bool mat = periods && periods->type == OOA_TRANSPORT_IEC_TRUEHD;
            const bool valid_rate = ac3 ? hz == 32000 || hz == 44100 || hz == 48000
                                        : (!mat && hz == 128000) || hz == 176400 || hz == 192000;
            return valid_rate &&
                   b.carrier_frames && b.byte_count == std::uint64_t{b.carrier_frames} * lanes * 2 &&
                   b.first_carrier_frame <= UINT64_MAX - b.carrier_frames &&
                   (!rate || (hz == rate && lanes * 2 == stride && b.first_carrier_frame >= next));
        }
    } capture;
    Mode mode{};
    State state{State::open};
    bool draining{};
    ooa::iec::DtsIvReader reader{ooa::iec::DtsIvReader::Mode::receive};
    ooa::iec::DtsIvHeader header;
    std::string error;

    // Keep the candidate until its complete physical AU has passed the
    // framing checks. A corrupt length can cover the next good preamble.
    // At most eight periods of 65536 bytes are needed from a candidate.
    std::vector<std::uint8_t> wire;
    std::size_t head{}, checked{};
    std::uint64_t offset{}, last_end{}, origin{}, segment{}, pause_frames{}, pause_start{};
    unsigned gap_hint{};
    bool dts_stopped{};
    std::string_view last_au_error{};

    ooa::iec::Bytes candidate() const noexcept { return ooa::iec::Bytes(wire).subspan(head); }

    void advance(std::size_t count) {
        offset += count;
        head += count;
        if (head >= wire.size() - head) {
            wire.erase(wire.begin(), wire.begin() + static_cast<std::ptrdiff_t>(head));
            head = 0;
        }
    }

    void seek_pa(ooa::iec::Bytes& input) {
        // Keep a partial Pa/Pb across reads, including an odd byte cut.
        auto skip = [this](ooa::iec::Bytes bytes) {
            constexpr std::array<std::uint8_t, 4> sync{0x72, 0xf8, 0x1f, 0x4e};
            std::size_t n = 0;
            if (capture.rate) {
                // Stamped buffers start on lane zero. A sync word in
                // another lane or between samples cannot begin a period.
                while (n < bytes.size() && !std::equal(sync.begin(), sync.end(), bytes.begin() + n))
                    n += capture.stride;
                return n;
            }
            while (n < bytes.size()) {
                const auto tail = bytes.subspan(n);
                n += static_cast<std::size_t>(std::ranges::find(tail, sync.front()) - tail.begin());
                const auto prefix = bytes.subspan(n, std::min(sync.size(), bytes.size() - n));
                if (std::equal(prefix.begin(), prefix.end(), sync.begin())) break;
                ++n;
            }
            return n;
        };
        advance(skip(candidate()));
        if (candidate().empty()) {
            const auto n = skip(input);
            offset += n;
            input = input.subspan(n);
        }
    }

    std::size_t aligned_end(std::size_t length) const {
        // A pause preamble can be part way through a carrier frame.
        // Stamped input still has to be consumed in complete frames.
        const auto stride = capture.stride;
        return (checked + length + stride - 1) / stride * stride;
    }

    bool fill(ooa::iec::Bytes& input, std::size_t length) {
        length = aligned_end(length);
        const auto available = candidate().size();
        if (available >= length) return true;
        if (input.empty()) return false;
        const auto extra = input.first(std::min(input.size(), length - available));
        wire.insert(wire.end(), extra.begin(), extra.end());
        input = input.subspan(extra.size());
        return available + extra.size() == length;
    }

    void reset_dts_candidate() {
        reader = ooa::iec::DtsIvReader(ooa::iec::DtsIvReader::Mode::receive);
        checked = 0;
        header = {};
    }

    void restart(bool sequence_error = false) {
        if (capture.rate && reader.pending() && !sequence_error) {
            // A later interruption leaves the earlier, validated periods
            // intact. Resume at the first unverified Pa.
            advance(checked);
        } else if (!reader.carrier_rate) {
            // A failed cold candidate must advance.
            advance(capture.stride);
        } else if (!checked || reader.pending()) {
            // Retry the very same audio Pa without the old codec history.
            // Its preceding pause remains valid until the search moves on.
            reset_dts_candidate();
            return;
        }
        clear_history();
    }

    void clear_history() {
        // A gap drops codec history. Complete pauses still belong to
        // the interval since the last delivery, including a confirmed STOP.
        if (periods) {
            periods->restart();
            checked = 0;
            return;
        }
        reset_dts_candidate();
        pause_frames = 0;
        gap_hint = 0;
        dts_stopped = false;
    }

    void deliver(ooa_transport_access_unit& out, ooa_transport_sync_unit* sync) {
        if (sync) {
            // Replaying a corrupt tail clears the framing history. Keep
            // the completion condition of the last delivered physical AU.
            last_au_error = reader.finish();
            sync->segment_index = segment;
            // The new carrier can have a different number of lanes.
            sync->discarded_bytes = (pause_frames ? pause_start : offset) - last_end;
            dts_stopped = false;
        }
        out.bytes = reader.payload().data();
        out.byte_count = static_cast<std::uint32_t>(reader.payload().size());
        out.byte_offset = offset;
        out.first_carrier_frame = (offset - origin) / (2 * reader.channels);
        out.pause_carrier_frames = std::exchange(pause_frames, 0);
        out.first_gap_samples = std::exchange(gap_hint, 0);
        out.carrier_rate_hz = reader.carrier_rate;
        out.carrier_channels = reader.channels;
        out.carrier_frames = reader.frames;
        out.bursts_per_au = reader.bursts;
        out.delay_factor = reader.delay_factor;
        out.mapping = !reader.delay_factor ? OOA_TRANSPORT_DTS_IV_HD :
                      reader.fefe ? OOA_TRANSPORT_DTS_IV_FEFE : OOA_TRANSPORT_DTS_IV_RAW;
        if (reader.delay_factor)
            out.nominal_delay_frames = reader.frames + reader.frames / reader.delay_factor;
        advance(checked);
        last_end = offset;
        checked = 0;
    }

    ooa_transport_status read_period(ooa::iec::Bytes& input, ooa_transport_access_unit& out,
                                     ooa_transport_sync_unit* sync, bool boundary);
    ooa_transport_status read(ooa::iec::Bytes& input, ooa_transport_access_unit& out,
                              ooa_transport_sync_unit* sync, bool boundary = false);
    ooa_transport_status read_timed(ooa::iec::Bytes& input, const ooa_transport_delivery* block,
                                    ooa_transport_timed_unit& out);
};

// Pause intervals are measured in four-byte IEC 60958 frames. A MAT
// carrier frame spans four of them. Keep any unaligned prefix in checked.
ooa_transport_status ooa_transport_receiver::read_period(ooa::iec::Bytes& input, ooa_transport_access_unit& out,
                                                         ooa_transport_sync_unit* sync, bool boundary) {
    using ooa::iec::word;
    auto& stream = *periods;
    const unsigned stride = 2 * stream.lanes();
    const bool ending = draining || boundary;
    const auto reject = [&](std::string_view why) {
        state = State::failed;
        error = why;
        out.error = error.c_str();
        out.byte_offset = offset + checked;
        return OOA_TRANSPORT_REJECTED;
    };

    for (;;) {
        const bool acquiring = !stream.info.period.carrier_rate_hz;
        if (sync && acquiring && !checked) seek_pa(input);
        if (ending && candidate().empty()) {
            if (boundary) return OOA_TRANSPORT_NEED_INPUT;
            if (!last_end) return reject("no complete IEC period");
            if (stream.mat) {
                if (const auto failure = stream.mat->finish(); !failure.empty()) return reject(failure);
            }
            if (sync) sync->discarded_bytes = offset - last_end - pause_frames * stride;
            out.pause_carrier_frames = pause_frames;
            out.first_gap_samples = gap_hint;
            state = State::finished;
            return OOA_TRANSPORT_END;
        }

        std::string_view failure;
        if (!fill(input, 8)) {
            if (!ending) return OOA_TRANSPORT_NEED_INPUT;
            failure = "truncated IEC preamble";
        } else {
            const auto read_word = [&](unsigned at) { return word(candidate(), checked + at); };
            const auto pc = read_word(4), pd = read_word(6);
            if (read_word(0) != 0xf872 || read_word(2) != 0x4e1f) {
                failure = "invalid IEC sync";
            } else if (pc == 3 || pc == 0x103) {
                if (!fill(input, 12) && !ending) return OOA_TRANSPORT_NEED_INPUT;
                if (pd != 32 || candidate().size() - checked < 12 || read_word(10)) {
                    failure = "invalid IEC pause";
                } else {
                    const auto interval = stream.type == OOA_TRANSPORT_IEC_AC3 ? 12u : 16u;
                    unsigned n = 12;
                    while (fill(input, n + 1) && !candidate()[checked + n]) {
                        if (!fill(input, n + 4) && !ending) return OOA_TRANSPORT_NEED_INPUT;
                        if (n + 4 >= 2 * interval || candidate().size() - checked < n + 4 ||
                            read_word(n) || read_word(n + 2)) {
                            failure = "invalid IEC pause spacing";
                            break;
                        }
                        n += 4;
                    }
                    if (failure.empty() && !ending && candidate().size() == checked + n)
                        return OOA_TRANSPORT_NEED_INPUT;
                    if (failure.empty() && pc == 0x103 && stream.mat && !sync) failure = stream.mat->finish();
                    if (failure.empty()) {
                        if (!pause_frames && !checked) gap_hint = read_word(8);
                        if (pc == 0x103) {
                            stream.restart();
                            stream.stopped = true;
                        }
                        checked += n;
                        pause_frames += checked / stride;
                        advance(checked - checked % stride);
                        checked %= stride;
                        continue;
                    }
                }
            } else if (checked) {
                failure = "misaligned IEC pause";
            } else if ((pc & 31u) != stream.type) {
                failure = "unexpected IEC data type";
            } else if (stream.type == OOA_TRANSPORT_IEC_TRUEHD &&
                       (pc != 22 || pd != ooa::detail::mat::period - ooa::detail::iec61937_overhead)) {
                failure = "invalid MAT preamble";
            } else if (const auto payload = ooa::iec::frame_bytes(pc, pd, stream.period_bytes()); !payload) {
                failure = "invalid IEC length";
            } else if (!fill(input, stream.period_bytes())) {
                if (!ending) return OOA_TRANSPORT_NEED_INPUT;
                failure = "truncated IEC period";
            } else {
                failure = stream.decode(candidate().first(stream.period_bytes()), payload, sync != nullptr);
            }
        }

        if (!failure.empty()) {
            if (!sync) return reject(failure);
            // If the coded clock changed, retry this same period without
            // history. A cold failure must make forward progress.
            if (acquiring) advance(capture.stride);
            // On the same MAT period, retain the boundary of verified
            // FBA data across the decoder reset.
            const auto retry = !acquiring && stream.mat ? stream.mat->retry_offset() : 0;
            clear_history();
            if (retry) stream.mat.emplace(true, retry);
            continue;
        }

        auto& desc = stream.info.period;
        if (capture.rate && capture.rate != desc.carrier_rate_hz)
            return reject("IEC data disagrees with capture format");
        if (acquiring) {
            origin = offset;
            if (last_end) ++segment;
        }
        if (sync) sync->discarded_bytes = offset - last_end - pause_frames * stride;
        desc.first_carrier_frame = (offset - origin) / stride;
        out.byte_offset = offset;
        out.pause_carrier_frames = std::exchange(pause_frames, 0);
        out.first_gap_samples = std::exchange(gap_hint, 0);
        out.carrier_frames = desc.carrier_frames;
        advance(stream.period_bytes());
        last_end = offset;
        return OOA_TRANSPORT_OK;
    }
}

ooa_transport_status ooa_transport_receiver::read(ooa::iec::Bytes& input, ooa_transport_access_unit& out,
                                                  ooa_transport_sync_unit* sync, bool boundary) {
    if (periods) return read_period(input, out, sync, boundary);
    const auto reject = [&](std::string_view message, std::uint64_t at) {
        state = State::failed;
        error = message;
        out.error = error.c_str();
        out.byte_offset = at;
        return OOA_TRANSPORT_REJECTED;
    };
    for (;;) {
        bool acquiring = sync && !reader.carrier_rate;
        if (acquiring && !pause_frames && !checked && !header.period_bytes) seek_pa(input);
        if ((draining || boundary) && candidate().empty()) {
            if (boundary) return OOA_TRANSPORT_NEED_INPUT;
            if (sync) sync->segment_index = segment;
            if (acquiring && offset) {
                if (!last_end) return reject("no synchronized DTS type IV access unit", offset);
                if (!last_au_error.empty()) return reject(last_au_error, last_end);
                sync->discarded_bytes = offset - last_end;
            } else {
                if (const auto failure = reader.finish(); !failure.empty()) return reject(failure, offset);
                out.pause_carrier_frames = pause_frames;
                out.first_gap_samples = gap_hint;
            }
            state = State::finished;
            return OOA_TRANSPORT_END;
        }
        // A stamped capture identifies the width even for synchronizing
        // pauses ahead of the first audio burst (IEC 61937-1 §7.2).
        const auto lanes = capture.rate ? capture.stride / 2 : reader.channels;
        if (!header.period_bytes && fill(input, 8)) {
            auto failure = header.parse(candidate().subspan(checked, 8), reader.pending() ? 0u : lanes, sync != nullptr);
            if (failure.empty() && checked && !reader.pending() && !header.pause)
                failure = "misaligned audio after DTS pause";
            if (!failure.empty()) {
                if (!sync) return reject(failure, offset + checked);
                restart();
                continue;
            }
            if (!header.pause && dts_stopped && reader.carrier_rate) {
                // Keep the old reader through trailing pauses for finish().
                // The strict API cannot signal a new decoder segment.
                if (!sync) return reject("DTS audio after STOP", offset);
                reader = ooa::iec::DtsIvReader(ooa::iec::DtsIvReader::Mode::receive);
                acquiring = true;
            }
        }
        if (header.flagged || header.associated) {
            // A flagged payload or another service cannot start stream 0,
            // even at an embedded Pa. A capture gap ends its span.
            const auto end = 8 + header.pd + (header.pd & 1);
            const bool complete = fill(input, end);
            if (!header.flagged) {
                // A false associated Pa must not conceal a complete main
                // service. Check the wrapper before trusting its exclusion.
                const auto available = candidate().subspan(checked);
                const auto burst = complete ? available.first(end) : available;
                if (header.invalid_associated_payload(burst)) {
                    restart();
                    continue;
                }
            }
            if (!complete && !draining && !boundary) return OOA_TRANSPORT_NEED_INPUT;
            advance(std::min(aligned_end(end), candidate().size()));
            clear_history();
            continue;
        }
        const bool complete = header.period_bytes && fill(input, header.period_bytes);
        auto period = candidate().subspan(checked);
        if (complete) period = period.first(header.period_bytes);
        if (header.period_bytes && !header.pause) {
            if (acquiring && capture.rate && !reader.pending()) {
                const auto contiguous = (offset - capture.start_offset) / capture.stride;
                const auto elapsed = last_end ? (offset - last_end) / capture.stride + capture.missing : UINT64_MAX;
                if (header.capture_continuation(period, capture.stride, contiguous, elapsed)) {
                    // Keep an orphan's payload opaque only if the entire
                    // period arrives. A truncated candidate remains searchable.
                    if (complete) {
                        advance(period.size());
                        clear_history();
                        continue;
                    }
                    if (!draining && !boundary) return OOA_TRANSPORT_NEED_INPUT;
                }
            }
            // A false long period can already contain the next complete
            // AU. Check the available prefix before waiting for more data.
            const auto result = reader.push(header, period, sync != nullptr);
            if (!result.error.empty()) {
                if (!sync) return reject(result.error, result.sequence_error ? offset : offset + checked);
                restart(result.sequence_error);
                continue;
            }
            acquiring |= result.new_segment;
        }
        if (header.pause) {
            const auto length = header.pause_length(period, checked == 0, draining || boundary);
            if (!length) return OOA_TRANSPORT_NEED_INPUT;
            if (!*length) {
                if (!sync) return reject("invalid DTS pause sequence", offset + checked);
                restart();
                continue;
            }
            if (!pause_frames && !checked) {
                pause_start = offset;
                gap_hint = ooa::iec::word(period, 8);
            }
            if (header.stop) dts_stopped = true;
            // Keep the origin aligned for resynchronisation. While no AU
            // is pending, checked is the pause prefix in this carrier frame.
            const auto stride = 2u * lanes;
            checked += *length;
            pause_frames += checked / stride;
            advance(checked - checked % stride);
            checked %= stride;
            header = {};
            continue;
        }
        if (!complete) {
            if (!draining && !boundary) return OOA_TRANSPORT_NEED_INPUT;
            if (!sync) {
                if (candidate().size() == checked)
                    return reject(reader.pending() ? "truncated DTS-UHD sequence" : "misaligned DTS pause", offset);
                return reject(header.period_bytes ? "truncated IEC period" : "truncated IEC preamble", offset + checked);
            }
            restart();
            continue;
        }
        checked += period.size();
        header = {};
        if (reader.pending()) continue;
        if (capture.rate && (reader.carrier_rate != capture.rate || reader.channels * 2 != capture.stride))
            return reject("DTS type IV carrier disagrees with capture format", offset);
        if (acquiring) {
            origin = offset;
            if (last_end) ++segment;
        }
        deliver(out, sync);
        return OOA_TRANSPORT_OK;
    }
}

ooa_transport_status ooa_transport_receiver::read_timed(ooa::iec::Bytes& input, const ooa_transport_delivery* block,
                                                        ooa_transport_timed_unit& out) {
    auto& unit = out.sync.unit;
    const auto stamp = [&](ooa_transport_status status) {
        // A false length can leave bytes beyond this AU in lookahead.
        if (status == OOA_TRANSPORT_OK)
            out.capture_first_carrier_frame = capture.next - candidate().size() / capture.stride - unit.carrier_frames;
        if (status == OOA_TRANSPORT_OK || status == OOA_TRANSPORT_END)
            out.missing_carrier_frames = std::exchange(capture.missing, 0);
        return status;
    };
    if (block && !capture.rate) {
        capture = {block->first_carrier_frame, 0, block->carrier_rate_hz, block->carrier_channels * 2};
    } else if (block && block->first_carrier_frame > capture.next) {
        // Drain complete older AUs without joining fragments across a
        // clock jump. Until that replay ends the new offer is untouched.
        ooa::iec::Bytes empty;
        const auto status = read(empty, unit, &out.sync, true);
        if (status != OOA_TRANSPORT_NEED_INPUT) return stamp(status);
        clear_history();
        capture.missing += block->first_carrier_frame - capture.next;
        capture.next = block->first_carrier_frame;
        capture.start_offset = offset;
    }
    const auto size = input.size();
    const auto status = read(input, unit, &out.sync);
    capture.next += (size - input.size()) / capture.stride;
    return stamp(status);
}

namespace {
ooa_transport_status OOA_TRANSPORT_CALL create(std::uint32_t format, ooa_transport** out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = nullptr;
    try {
        auto handle = std::make_unique<ooa_transport>();
        switch (format) {
        case OOA_TRANSPORT_AC3: handle->pack = ooa::pack_iec61937_ac3; break;
        case OOA_TRANSPORT_DTS_CORE: handle->pack = ooa::pack_iec61937_dts_core; break;
        case OOA_TRANSPORT_DTS_HD: handle->hd.emplace(); break;
        case OOA_TRANSPORT_DTS_HD_2CH: handle->hd.emplace(ooa::DtsHdBurstPacker::Carrier::two_channel); break;
        case OOA_TRANSPORT_TRUEHD_MAT: handle->mat = std::make_unique<ooa::TruehdMatPacker>(); break;
        default: return OOA_TRANSPORT_INVALID_ARGUMENT;
        }
        *out = handle.release();
        return OOA_TRANSPORT_OK;
    } catch (const std::bad_alloc&) {
        return OOA_TRANSPORT_OUT_OF_MEMORY;
    } catch (...) {
        return OOA_TRANSPORT_INTERNAL_ERROR;
    }
}

template<bool Fefe>
ooa_transport_status OOA_TRANSPORT_CALL create_dts_uhd(std::uint32_t channels, std::uint32_t count,
                                                       std::uint32_t factor, ooa_transport** out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = nullptr;
    const ooa::iec::UhdSequence sequence{channels, count, factor, Fefe};
    if (!sequence.valid()) return OOA_TRANSPORT_INVALID_ARGUMENT;
    try {
        auto handle = std::make_unique<ooa_transport>();
        handle->uhd.emplace(ooa_transport::Uhd{sequence});
        *out = handle.release();
        return OOA_TRANSPORT_OK;
    } catch (const std::bad_alloc&) {
        return OOA_TRANSPORT_OUT_OF_MEMORY;
    }
}

ooa_transport_status OOA_TRANSPORT_CALL create_dts_compatible(std::uint32_t presentation,
                                                              ooa_transport** out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = nullptr;
    if (presentation >= 8) return OOA_TRANSPORT_INVALID_ARGUMENT;
    auto* handle = new (std::nothrow) ooa_transport;
    if (!handle) return OOA_TRANSPORT_OUT_OF_MEMORY;
    handle->compatible.emplace(ooa::iec::CompatibleCore{presentation});
    *out = handle;
    return OOA_TRANSPORT_OK;
}

// Empty input is reserved for finish. Only MAT emits a pending tail.
template<class Result>
ooa_transport_status process(ooa_transport& h, std::span<const std::uint8_t> au,
                             Result& out) noexcept {
    const auto state = h.state.load(std::memory_order_relaxed);
    if (state == State::failed) return OOA_TRANSPORT_INVALID_STATE;
    if (state == State::finished)
        return au.empty() ? OOA_TRANSPORT_OK : OOA_TRANSPORT_INVALID_STATE;
    // Reserve the complete AU before advancing a clock or a PBR buffer.
    if (h.output) {
        const auto required = au.empty() ? unsigned(h.mat && h.mat->pending()) : h.periods_per_push();
        if (!h.output->fits(required)) return OOA_TRANSPORT_OUTPUT_FULL;
    }
    try {
        const auto reject = [&](std::string_view message, std::uint64_t offset) {
            h.state = State::failed;
            h.error = message;
            out.error = h.error.c_str();
            out.error_offset = offset;
            return OOA_TRANSPORT_REJECTED;
        };
        h.bursts.clear();
        Programme source;
        if (h.mat) {
            auto result = au.empty() ? h.mat->finish() : h.mat->push(au);
            if (!result.error.empty()) return reject(result.error, result.byte_offset);
            h.bursts = std::move(result.bursts);
            source.rate = h.mat->source_rate();
        } else if (h.uhd) {
            auto& uhd = *h.uhd;
            if (au.empty()) {
                const auto error = uhd.framer.finish();
                if (!error.empty()) return reject(error, h.offset);
            } else {
                const auto frame = uhd.framer.probe(au, true);
                if (!frame.error.empty()) return reject(frame.error, h.offset);
                if (frame.consumed_bytes != au.size())
                    return reject("trailing data after DTS-UHD access unit", h.offset + frame.consumed_bytes);
                const auto error = uhd.sequence.pack(frame, au, h.bursts);
                if (!error.empty()) return reject(error, h.offset);
                source.rate = frame.sample_rate;
            }
        } else if (h.compatible) {
            if (au.empty()) {
                if (h.compatible->span.pending()) return reject("incomplete DTS Core frame", h.offset);
            } else {
                auto result = h.compatible->push(au);
                if (!result.error.empty()) return reject(result.error, h.offset + result.byte_offset);
                source.rate = result.source_rate_hz;
                source.channels = result.source_channels;
                if (!h.compatible->span.pending()) h.bursts.push_back(std::move(result.burst));
            }
        } else if (!au.empty()) {
            auto result = h.hd ? h.hd->push(au) : h.pack(au);
            if (!result.error.empty()) return reject(result.error, h.offset + result.byte_offset);
            // IEC 61937-3 §5.3.3 fixes the syncframe block count across bursts.
            if (h.ac3_blocks && h.ac3_blocks != result.blocks_per_syncframe)
                return reject("E-AC-3 syncframe block count changed", h.offset);
            h.ac3_blocks = result.blocks_per_syncframe;
            source.rate = result.source_rate_hz;
            source.channels = result.source_channels;
            source.eac3_channel_map = result.eac3_channel_map;
            source.flags = evidence(result);
            h.bursts.push_back(std::move(result.burst));
        }
        for (const auto& burst : h.bursts) {
            if (h.carrier_rate_hz && h.carrier_rate_hz != burst.carrier_rate_hz)
                return reject("carrier rate changed", h.offset);
            h.carrier_rate_hz = burst.carrier_rate_hz;
            out.bursts[out.burst_count++] = {
                burst.bytes.data(), static_cast<std::uint32_t>(burst.bytes.size()),
                burst.carrier_rate_hz, burst.carrier_channels, burst.carrier_frames, burst.pc, burst.pd};
        }
        h.offset += au.size();
        if (h.output && !h.bursts.empty()) h.output->publish(h.bursts, source);
        if (au.empty()) h.state.store(State::finished, std::memory_order_release);
        return OOA_TRANSPORT_OK;
    } catch (const std::bad_alloc&) {
        h.state = State::failed;
        return OOA_TRANSPORT_OUT_OF_MEMORY;
    } catch (...) {
        h.state = State::failed;
        return OOA_TRANSPORT_INTERNAL_ERROR;
    }
}

ooa_transport_status OOA_TRANSPORT_CALL push(ooa_transport* handle, const std::uint8_t* au,
                                             std::uint32_t size, ooa_transport_result* out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = {};
    if (!handle || handle->uhd || !au || !size) return OOA_TRANSPORT_INVALID_ARGUMENT;
    return process(*handle, {au, size}, *out);
}

ooa_transport_status OOA_TRANSPORT_CALL push_sequence(ooa_transport* handle, const std::uint8_t* au,
                                                      std::uint32_t size, ooa_transport_sequence* out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = {};
    if (!handle || !au || !size) return OOA_TRANSPORT_INVALID_ARGUMENT;
    return process(*handle, {au, size}, *out);
}

ooa_transport_status OOA_TRANSPORT_CALL finish(ooa_transport* handle, ooa_transport_result* out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = {};
    if (!handle) return OOA_TRANSPORT_INVALID_ARGUMENT;
    return process(*handle, {}, *out);
}

ooa_transport_status OOA_TRANSPORT_CALL reset(ooa_transport* handle) noexcept {
    if (!handle) return OOA_TRANSPORT_INVALID_ARGUMENT;
    if (handle->mat) handle->mat->reset();
    if (handle->hd) handle->hd->reset();
    if (handle->compatible) handle->compatible->reset();
    if (handle->uhd) handle->uhd->framer = {};
    if (handle->output) handle->output->reset();
    handle->state = State::open;
    handle->offset = 0;
    handle->carrier_rate_hz = 0;
    handle->ac3_blocks = 0;
    handle->bursts.clear();
    handle->error.clear();
    return OOA_TRANSPORT_OK;
}

void OOA_TRANSPORT_CALL destroy(ooa_transport* handle) noexcept {
    delete handle;
}

ooa_transport_status OOA_TRANSPORT_CALL prepare_output(ooa_transport* handle, std::uint16_t periods) noexcept {
    if (!handle || (periods && periods < handle->periods_per_push())) return OOA_TRANSPORT_INVALID_ARGUMENT;
    if (handle->offset || handle->state != State::open) return OOA_TRANSPORT_INVALID_STATE;
    try {
        handle->output = periods ? std::make_unique<OutputQueue>(periods) : nullptr;
        return OOA_TRANSPORT_OK;
    } catch (const std::bad_alloc&) {
        return OOA_TRANSPORT_OUT_OF_MEMORY;
    }
}

ooa_transport_status OOA_TRANSPORT_CALL read_output(ooa_transport* handle, std::uint8_t* dst,
                                                   std::uint32_t capacity, ooa_transport_delivery* out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = {};
    if (!handle || !dst || !capacity) return OOA_TRANSPORT_INVALID_ARGUMENT;
    // Acquire the final state before the write position so END can only
    // follow publication and consumption of the final period.
    const auto state = handle->state.load(std::memory_order_acquire);
    if (!handle->output || state == State::failed) return OOA_TRANSPORT_INVALID_STATE;
    return handle->output->read(dst, capacity, state == State::finished, *out);
}

ooa_transport_status OOA_TRANSPORT_CALL peek_output_info(ooa_transport* handle, ooa_transport_period_info* out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = {};
    if (!handle) return OOA_TRANSPORT_INVALID_ARGUMENT;
    const auto state = handle->state.load(std::memory_order_acquire);
    if (!handle->output || state == State::failed) return OOA_TRANSPORT_INVALID_STATE;
    return handle->output->peek(state == State::finished, *out);
}

ooa_transport_status OOA_TRANSPORT_CALL peek_output(ooa_transport* handle, ooa_transport_period* out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    ooa_transport_period_info info{};
    const auto status = peek_output_info(handle, &info);
    *out = info.period;
    return status;
}

ooa_transport_status OOA_TRANSPORT_CALL create_dts_receiver(ooa_transport_receiver** out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = new (std::nothrow) ooa_transport_receiver;
    return *out ? OOA_TRANSPORT_OK : OOA_TRANSPORT_OUT_OF_MEMORY;
}

void OOA_TRANSPORT_CALL destroy_receiver(ooa_transport_receiver* handle) noexcept { delete handle; }

ooa_transport_status OOA_TRANSPORT_CALL reset_receiver(ooa_transport_receiver* handle) noexcept {
    if (!handle) return OOA_TRANSPORT_INVALID_ARGUMENT;
    auto periods = std::move(handle->periods);
    *handle = ooa_transport_receiver{};
    if (periods) {
        periods->restart();
        periods->stopped = false;
        periods->abandoned = 0;
        handle->periods = std::move(periods);
    }
    return OOA_TRANSPORT_OK;
}

ooa_transport_status receive(ooa_transport_receiver* handle, const std::uint8_t* data, std::uint32_t size,
                             ooa_transport_receiver::Mode mode, ooa_transport_timed_unit& result,
                             const ooa_transport_delivery* block = nullptr, bool period = false) noexcept {
    if (!handle || (size && !data)) return OOA_TRANSPORT_INVALID_ARGUMENT;
    auto& h = *handle;
    using Mode = ooa_transport_receiver::Mode;
    auto& out = result.sync.unit;
    if (bool(h.periods) != period) return OOA_TRANSPORT_INVALID_STATE;
    if (h.mode != Mode::unbound && h.mode != mode) return OOA_TRANSPORT_INVALID_STATE;
    if (block && !h.capture.accepts(*block, h.periods.get())) return OOA_TRANSPORT_INVALID_ARGUMENT;
    const bool eof = !size && ((!period && mode == Mode::strict) || !data);
    if (h.state == State::failed || (h.draining && !eof)) return OOA_TRANSPORT_INVALID_STATE;
    if (h.state == State::finished) return OOA_TRANSPORT_END;
    h.mode = mode;
    h.draining = eof;
    try {
        ooa::iec::Bytes input(data, size);
        const auto status = mode == Mode::timed ? h.read_timed(input, block, result)
                                                : h.read(input, out, mode == Mode::search ? &result.sync : nullptr);
        out.consumed_bytes = size - static_cast<std::uint32_t>(input.size());
        return status;
    } catch (const std::bad_alloc&) {
        h.state = State::failed;
        return OOA_TRANSPORT_OUT_OF_MEMORY;
    } catch (...) {
        h.state = State::failed;
        return OOA_TRANSPORT_INTERNAL_ERROR;
    }
}

ooa_transport_status OOA_TRANSPORT_CALL receive_dts(ooa_transport_receiver* handle, const std::uint8_t* data,
                                                   std::uint32_t size, ooa_transport_access_unit* out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    ooa_transport_timed_unit result{};
    const auto status = receive(handle, data, size, ooa_transport_receiver::Mode::strict, result);
    *out = result.sync.unit;
    return status;
}

ooa_transport_status OOA_TRANSPORT_CALL receive_dts_sync(ooa_transport_receiver* handle, const std::uint8_t* data,
                                                        std::uint32_t size, ooa_transport_sync_unit* out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    ooa_transport_timed_unit result{};
    const auto status = receive(handle, data, size, ooa_transport_receiver::Mode::search, result);
    *out = result.sync;
    return status;
}

ooa_transport_status OOA_TRANSPORT_CALL receive_dts_timed(ooa_transport_receiver* handle, const std::uint8_t* data,
                                                         const ooa_transport_delivery* block,
                                                         ooa_transport_timed_unit* out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = {};
    return receive(handle, data, block ? block->byte_count : 0, ooa_transport_receiver::Mode::timed, *out, block);
}

ooa_transport_status OOA_TRANSPORT_CALL create_period_receiver(std::uint32_t type,
                                                               ooa_transport_receiver** out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = nullptr;
    if (type != OOA_TRANSPORT_IEC_AC3 && type != OOA_TRANSPORT_IEC_EAC3 && type != OOA_TRANSPORT_IEC_TRUEHD)
        return OOA_TRANSPORT_INVALID_ARGUMENT;
    std::unique_ptr<ooa_transport_receiver> h(new (std::nothrow) ooa_transport_receiver);
    if (!h) return OOA_TRANSPORT_OUT_OF_MEMORY;
    h->periods.reset(new (std::nothrow) ooa_transport_receiver::Periods{});
    if (!h->periods) return OOA_TRANSPORT_OUT_OF_MEMORY;
    h->periods->type = type;
    *out = h.release();
    return OOA_TRANSPORT_OK;
}

ooa_transport_status period_input(ooa_transport_receiver* h, const std::uint8_t* data, std::uint32_t size,
                                  ooa_transport_receiver::Mode mode, const ooa_transport_delivery* block,
                                  ooa_transport_received_period* out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = {};
    ooa_transport_timed_unit result{};
    const auto status = receive(h, data, size, mode, result, block, true);
    const auto& unit = result.sync.unit;
    out->consumed_bytes = unit.consumed_bytes;
    out->byte_offset = unit.byte_offset;
    out->error = unit.error;
    if (status != OOA_TRANSPORT_OK && status != OOA_TRANSPORT_END) return status;
    auto& periods = *h->periods;
    out->segment_index = h->segment;
    out->discarded_bytes = result.sync.discarded_bytes;
    out->missing_carrier_frames = result.missing_carrier_frames;
    out->pause_carrier_frames = unit.pause_carrier_frames;
    out->first_gap_samples = unit.first_gap_samples;
    out->stop = std::exchange(periods.stopped, false);
    out->abandoned_bytes = std::exchange(periods.abandoned, 0);
    if (status == OOA_TRANSPORT_OK) {
        out->capture_first_carrier_frame = result.capture_first_carrier_frame;
        out->bytes = periods.audio.data();
        out->byte_count = static_cast<std::uint32_t>(periods.audio.size());
        out->access_units = periods.units;
        out->info = periods.info;
        if (periods.mat) out->acquisition_skip = periods.mat->acquisition_skip();
    }
    return status;
}

ooa_transport_status OOA_TRANSPORT_CALL receive_period(ooa_transport_receiver* h, const std::uint8_t* data,
                                                      std::uint32_t size, ooa_transport_received_period* out) noexcept {
    return period_input(h, data, size, ooa_transport_receiver::Mode::strict, nullptr, out);
}

ooa_transport_status OOA_TRANSPORT_CALL receive_period_sync(ooa_transport_receiver* h, const std::uint8_t* data,
                                                           std::uint32_t size, ooa_transport_received_period* out) noexcept {
    return period_input(h, data, size, ooa_transport_receiver::Mode::search, nullptr, out);
}

ooa_transport_status OOA_TRANSPORT_CALL receive_period_timed(ooa_transport_receiver* h, const std::uint8_t* data,
                                                            const ooa_transport_delivery* block,
                                                            ooa_transport_received_period* out) noexcept {
    return period_input(h, data, block ? block->byte_count : 0, ooa_transport_receiver::Mode::timed, block, out);
}
} // namespace

extern "C" OOA_TRANSPORT_PUBLIC ooa_transport_status OOA_TRANSPORT_CALL
ooa_transport_get_api(std::uint32_t major, std::uint32_t minor, std::uint32_t size, void* out) {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    constexpr std::uint32_t v1_0 = offsetof(ooa_transport_api_v1, prepare_output);
    constexpr std::uint32_t v1_2 = offsetof(ooa_transport_api_v1, create_dts_uhd);
    constexpr std::uint32_t v1_3 = offsetof(ooa_transport_api_v1, create_dts_compatible);
    constexpr std::uint32_t v1_4 = offsetof(ooa_transport_api_v1, create_dts_uhd_fefe);
    constexpr std::uint32_t v1_5 = offsetof(ooa_transport_api_v1, create_dts_receiver);
    constexpr std::uint32_t v1_6 = offsetof(ooa_transport_api_v1, receive_dts_sync);
    constexpr std::uint32_t v1_7 = offsetof(ooa_transport_api_v1, receive_dts_timed);
    constexpr std::uint32_t v1_8 = offsetof(ooa_transport_api_v1, peek_output_info);
    constexpr std::uint32_t v1_9 = offsetof(ooa_transport_api_v1, create_period_receiver);
    constexpr std::uint32_t sizes[]{v1_0, v1_2, v1_2, v1_3, v1_4, v1_5, v1_6, v1_7, v1_8, v1_9,
                                    sizeof(ooa_transport_api_v1)};
    static_assert(std::size(sizes) == OOA_TRANSPORT_ABI_MINOR + 1);
    if (major != OOA_TRANSPORT_ABI_MAJOR || minor > OOA_TRANSPORT_ABI_MINOR || size < sizes[minor])
        return OOA_TRANSPORT_ABI_MISMATCH;
    auto available = OOA_TRANSPORT_ABI_MINOR;
    while (size < sizes[available]) --available;
    const ooa_transport_api_v1 api{sizes[available], OOA_TRANSPORT_ABI_MAJOR,
                                   available, create, push, finish, reset, destroy,
                                   prepare_output, read_output, create_dts_uhd<false>, push_sequence,
                                   create_dts_compatible, create_dts_uhd<true>, peek_output,
                                   create_dts_receiver, receive_dts, reset_receiver, destroy_receiver,
                                   receive_dts_sync, receive_dts_timed, peek_output_info,
                                   create_period_receiver, receive_period, receive_period_sync, receive_period_timed};
    std::memcpy(out, &api, api.written_size);
    return OOA_TRANSPORT_OK;
}
