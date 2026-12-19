// SPDX-License-Identifier: Apache-2.0
#include <ooa/transport.h>

#include <ooa/dts_hd_burst.hpp>
#include <ooa/truehd_mat.hpp>
#include "dts_compatible.hpp"
#include "dts_uhd_burst.hpp"

#include <algorithm>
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

// One extra slot distinguishes full from empty. The producer moves complete
// periods into free slots and reclaims their buffers on reuse. The consumer
// never destroys a vector, even when a read crosses a period boundary.
class OutputQueue {
    std::vector<ooa::Iec61937Burst> slots_;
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

    void publish(std::span<ooa::Iec61937Burst> bursts) noexcept {
        auto pos = write_.load(std::memory_order_relaxed);
        for (auto& burst : bursts) {
            slots_[pos] = std::move(burst);
            pos = next(pos);
        }
        write_.store(pos, std::memory_order_release);
    }

    ooa_transport_status read(std::uint8_t* dst, std::uint32_t capacity, bool finished,
                              ooa_transport_delivery& out) noexcept {
        auto pos = read_.load(std::memory_order_relaxed);
        const auto end = write_.load(std::memory_order_acquire);
        if (pos == end) return finished ? OOA_TRANSPORT_END : OOA_TRANSPORT_NEED_INPUT;
        const auto& first = slots_[pos];
        const auto stride = 2u * first.carrier_channels;
        capacity -= capacity % stride;
        if (!capacity) return OOA_TRANSPORT_INVALID_ARGUMENT;
        out.first_carrier_frame = frames_;
        out.carrier_channels = first.carrier_channels;
        out.carrier_rate_hz = first.carrier_rate_hz;
        while (pos != end && out.byte_count < capacity) {
            const auto& bytes = slots_[pos].bytes;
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

ooa_transport_status OOA_TRANSPORT_CALL create_dts_uhd(std::uint32_t channels, std::uint32_t count,
                                                       std::uint32_t factor, ooa_transport** out) noexcept {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    *out = nullptr;
    const ooa::iec::UhdSequence sequence{channels, count, factor};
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
        if (h.mat) {
            auto result = au.empty() ? h.mat->finish() : h.mat->push(au);
            if (!result.error.empty()) return reject(result.error, result.byte_offset);
            h.bursts = std::move(result.bursts);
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
            }
        } else if (h.compatible) {
            if (au.empty()) {
                if (h.compatible->span.pending()) return reject("incomplete DTS Core frame", h.offset);
            } else {
                auto result = h.compatible->push(au);
                if (!result.error.empty()) return reject(result.error, h.offset + result.byte_offset);
                if (!h.compatible->span.pending()) h.bursts.push_back(std::move(result.burst));
            }
        } else if (!au.empty()) {
            auto result = h.hd ? h.hd->push(au) : h.pack(au);
            if (!result.error.empty()) return reject(result.error, h.offset + result.byte_offset);
            // IEC 61937-3 §5.3.3 fixes the syncframe block count across bursts.
            if (h.ac3_blocks && h.ac3_blocks != result.blocks_per_syncframe)
                return reject("E-AC-3 syncframe block count changed", h.offset);
            h.ac3_blocks = result.blocks_per_syncframe;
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
        if (h.output && !h.bursts.empty()) h.output->publish(h.bursts);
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
} // namespace

extern "C" OOA_TRANSPORT_PUBLIC ooa_transport_status OOA_TRANSPORT_CALL
ooa_transport_get_api(std::uint32_t major, std::uint32_t minor, std::uint32_t size, void* out) {
    if (!out) return OOA_TRANSPORT_INVALID_ARGUMENT;
    constexpr std::uint32_t v1_0 = offsetof(ooa_transport_api_v1, prepare_output);
    constexpr std::uint32_t v1_2 = offsetof(ooa_transport_api_v1, create_dts_uhd);
    constexpr std::uint32_t v1_3 = offsetof(ooa_transport_api_v1, create_dts_compatible);
    constexpr std::uint32_t sizes[]{v1_0, v1_2, v1_2, v1_3, sizeof(ooa_transport_api_v1)};
    static_assert(std::size(sizes) == OOA_TRANSPORT_ABI_MINOR + 1);
    if (major != OOA_TRANSPORT_ABI_MAJOR || minor > OOA_TRANSPORT_ABI_MINOR || size < sizes[minor])
        return OOA_TRANSPORT_ABI_MISMATCH;
    auto available = OOA_TRANSPORT_ABI_MINOR;
    while (size < sizes[available]) --available;
    const ooa_transport_api_v1 api{sizes[available], OOA_TRANSPORT_ABI_MAJOR,
                                   available, create, push, finish, reset, destroy,
                                   prepare_output, read_output, create_dts_uhd, push_sequence, create_dts_compatible};
    std::memcpy(out, &api, api.written_size);
    return OOA_TRANSPORT_OK;
}
