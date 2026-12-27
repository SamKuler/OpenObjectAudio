// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_mat.hpp>
#include "iec61937_internal.hpp"

#include <algorithm>

namespace ooa {
namespace {
using namespace detail::mat;
} // namespace

void TruehdMatPacker::emit(TruehdMatResult& result) {
    std::ranges::copy(prefix, payload_.begin());
    std::ranges::copy(divider, payload_.begin() + first_end);
    std::ranges::copy(suffix, payload_.begin() + second_end);
    const auto& map = probe_.presentations();
    const auto rate = carrier_rate(map.sample_rate, map.samples_per_unit);
    result.bursts.push_back(detail::pack_iec61937_be(
        payload_, rate, carrier_channels, carrier_frames, 0x16, static_cast<std::uint16_t>(payload_.size())));
    payload_.fill(0);
    cursor_ = 0;
    clock_ -= period;
}

TruehdMatResult TruehdMatPacker::push(std::span<const std::uint8_t> au) {
    if (!error_.empty()) return {error_, error_offset_, {}};
    const auto parsed = probe_.push(au);
    const auto fail = [&](std::string_view reason) {
        error_ = reason;
        error_offset_ = parsed.byte_offset;
        return TruehdMatResult{reason, error_offset_, {}};
    };
    if (parsed.status == TruehdStatus::error) return fail(parsed.error);
    if (parsed.status != TruehdStatus::unit_ready) return fail("truncated_unit");
    if (parsed.consumed_bytes != au.size()) return fail("trailing_unit_data");

    // Dolby TrueHD high-level bitstream description §§2.2, 4.1.3.
    // One nominal AU spans 2560 bytes. Use the modulo-65536 FIFO clock:
    // variable-rate AUs may start much closer together or farther apart.
    const auto timing = parsed.unit.input_timing;
    if (parsed.byte_offset)
        clock_ += elapsed_bytes(timing, last_timing_, probe_.presentations().samples_per_unit);
    last_timing_ = timing;
    TruehdMatResult result;
    // An AU can have finished exactly at the preceding period's trailer.
    // A start in the trailer or prefix advances to the first free byte.
    if (clock_ < second_end - period) return fail("mat_timing_overlap");
    if (clock_ >= second_end) {
        if (!cursor_ || clock_ >= period + second_end) return fail("mat_timing_gap");
        emit(result);
    }
    const auto start = static_cast<std::size_t>(std::max(clock_, static_cast<int>(sizeof(prefix))));
    if (start < cursor_) return fail("mat_timing_overlap");
    cursor_ = start;
    // The FIFO clock uses a 16-byte grid outside the 12-byte divider. An AU
    // which straddles it resumes immediately after the marker.
    while (!au.empty()) {
        if (cursor_ == first_end) cursor_ = middle;
        const std::size_t limit = cursor_ < first_end ? first_end : second_end;
        const auto length = std::min(au.size(), limit - cursor_);
        std::copy_n(au.begin(), length, payload_.begin() + cursor_);
        cursor_ += length;
        au = au.subspan(length);
        if (cursor_ == second_end) {
            emit(result);
            if (!au.empty()) cursor_ = sizeof(prefix);
        }
    }
    return result;
}

TruehdMatResult TruehdMatPacker::finish() {
    if (!error_.empty()) return {error_, error_offset_, {}};
    const auto parsed = probe_.finish();
    if (parsed.status == TruehdStatus::error)
        return {parsed.error, parsed.byte_offset, {}};
    TruehdMatResult result;
    if (cursor_) emit(result);
    return result;
}

void TruehdMatPacker::reset() noexcept {
    *this = {};
}

} // namespace ooa
