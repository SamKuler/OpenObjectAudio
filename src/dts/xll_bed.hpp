// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hd_unfold.hpp"
#include "xll_buffer.hpp"
#include <ooa/dts_decoder.hpp>

namespace ooa::dts {

struct CorePlane {
    SpeakerRole role;
    std::vector<std::int32_t> samples; // Signed Q23 on the Core sample clock.
};

// Original channel selectors place the back centre after side and rear
// pairs. Apply the same permutation to the roles and interleaved PCM.
void order_compatibility_bed(DtsPcmResult& result);

// Clock and routing only. A waiting mix can use these to update
// coefficient history during preroll without synthesizing audio.
[[nodiscard]] DtsPcmResult xll_interval(const HdLayout& layout, bool matrix);

// The ExSS packet can be complete even when the lossless contribution
// due on its clock is short. Both Core and standalone readers report it
// at the framing stage.
inline DtsPcmResult packet_failure(std::string_view error) {
    using Failure = DtsDecodeFailure;
    const auto failure = error.starts_with("unsupported_") ? Failure::unsupported :
                         error.starts_with("truncated_") ? Failure::framing : Failure::corrupt;
    return {.error = error, .failure = failure};
}

// Resolve the lossless frame on the current Core clock before selecting
// the reference filter bank or decoding any height or object extension.
class XllBedDecoder {
public:
    enum class Output { bed, loro, matrix, auto_heights, fixed_heights, objects };
    XllBedDecoder() = default;
    explicit XllBedDecoder(std::optional<unsigned> presentation, Output output = Output::bed)
        : selection_{presentation}, output_(output) {}
    const ExssSelection& selection() const noexcept { return selection_; }
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> access_unit);
    [[nodiscard]] std::string_view preroll(std::span<const std::uint8_t> access_unit);
    [[nodiscard]] DtsPcmResult standalone(std::span<const std::uint8_t> access_unit, bool preroll);
    [[nodiscard]] DtsPcmResult decode_asset(DtsAccessUnitResult& unit,
        std::span<const std::uint8_t> au, bool preroll, std::optional<DtsPresentation> presentation = {});
    [[nodiscard]] std::string_view select(DtsAccessUnitResult& unit, std::span<const std::uint8_t>& exss);
    [[nodiscard]] DtsPcmResult decode_selected(const DtsAccessUnitResult& unit,
        std::span<const std::uint8_t> exss, std::span<const CorePlane> core,
        std::optional<DtsPresentation> presentation = {});
    bool has_reference() const noexcept { return unfold_.has_reference(); }
    void clear_reference() noexcept { unfold_ = {}; }
    // Standalone prediction restarts in each frame. While the asset is
    // inactive only advance its peak-rate buffer and any pending fade.
    bool prefetch(DtsAccessUnitResult& unit, std::span<const std::uint8_t> exss);
    bool prefetched() const noexcept { return buffer_.prefetched(); }
    const HdLayout& layout() const noexcept { return layout_; }
    bool waiting() const noexcept { return interval_ != Interval::due; }
    bool switched() const noexcept { return interval_ == Interval::transition; }
    bool muted() const noexcept { return waiting(); }
    bool fade_in() const noexcept { return fade_in_; }
    bool missing_xll() const noexcept { return waiting() && delivery_ != Delivery::decoded; }
    void reset() noexcept { *this = XllBedDecoder(selection_.presentation, output_); }

private:
    ExssSelection selection_;
    Output output_{Output::bed};
    DtsPcmResult consume(std::span<const std::uint8_t> access_unit, bool preroll, bool standalone_only);
    HdLayout layout_;
    enum class Interval { due, waiting, transition };
    Interval interval_{};
    enum class Delivery { none, muted_only, decoded };
    Delivery delivery_{};
    bool fade_pending_{}, fade_in_{};
    XllBuffer buffer_;
    HdUnfold unfold_;
    bool with_core_{};
};

} // namespace ooa::dts
