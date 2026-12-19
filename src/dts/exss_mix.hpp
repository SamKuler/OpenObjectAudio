// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hd_layout.hpp"
#include <ooa/dts_decoder.hpp>

namespace ooa::dts {

struct MixDrcReport {
    unsigned requested_percent{}, asset_mask{}, rev2_mask{}, custom_mask{};
};

struct MixXllReport {
    unsigned asset_mask{}, core_mask{}, muted_mask{}, fade_in_mask{};
};

// One worker per presentation. Each active asset has its own prediction,
// synthesis and coefficient history, keyed by ID rather than wire order.
//
// With resample set, a supplementary voice at 48 or 96 kHz joins a primary
// at the other rate. Output then lags input by one AU: decode() returns an
// empty success while it holds the first AU, and finish() drains the last.
class ExssMixDecoder {
public:
    explicit ExssMixDecoder(unsigned presentation, unsigned drc_percent = 100, bool resample = false);
    ExssMixDecoder(const ExssMixDecoder&);
    ~ExssMixDecoder();
    void reset() noexcept;
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> au, bool preroll = false);
    [[nodiscard]] DtsPcmResult finish();
    bool holding() const noexcept;
    bool resampling() const noexcept;
    const ExssSelection& selection() const noexcept { return selection_; }
    unsigned asset_mask() const noexcept;
    unsigned pending_core_aus(bool include_preroll = true) const noexcept;
    unsigned exss_core_aus() const noexcept;
    unsigned grouped_fallback_aus() const noexcept;
    const MixDrcReport& drc_report() const noexcept { return report_; }
    const MixXllReport& xll_report() const noexcept { return xll_; }
    bool missing_xll() const noexcept;
    bool muted() const noexcept { return all_muted_; }
    bool fade_in() const noexcept { return all_faded_; }

private:
    struct State;
    ExssSelection selection_;
    MixDrcReport report_;
    MixXllReport xll_;
    bool all_muted_{}, all_faded_{}, resample_{};
    std::unique_ptr<State> state_;
    void deliver(const MixDrcReport& drc, const MixXllReport& xll) noexcept;
};

} // namespace ooa::dts
