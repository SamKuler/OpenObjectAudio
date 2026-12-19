// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "lbr_frame.hpp"
#include "hd_layout.hpp"
#include <ooa/dts_decoder.hpp>
#include <optional>

namespace ooa::dts {

// One LBR programme, including unapplied tonal envelopes and filter history.
class LbrDecoder {
public:
    explicit LbrDecoder(std::optional<unsigned> presentation = {}, lbr::Mix mix = lbr::Mix::original);
    LbrDecoder(const LbrDecoder&);
    ~LbrDecoder();
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> access_unit);
    [[nodiscard]] DtsPcmResult decode_asset(const DtsAccessUnitResult& unit, std::span<const std::uint8_t> au, bool);
    void reset() noexcept;
    const ExssSelection& selection() const noexcept { return selection_; }

private:
    struct State;
    ExssSelection selection_;
    ExssStatics statics_;
    lbr::Mix mix_;
    std::unique_ptr<State> state_;
    bool failed_{};
};

} // namespace ooa::dts
