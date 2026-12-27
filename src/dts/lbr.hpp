// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "lbr_frame.hpp"
#include "hd_layout.hpp"
#include <ooa/dts_decoder.hpp>
#include <optional>

namespace ooa::dts {

// Two independent namespaces: coding slots and the four-bit contributor
// indices in Table 9-38. LFE is a separate chunk, outside both lists.
struct LbrOrder {
    std::vector<SpeakerRole> source, contributors;
    void validate(unsigned groups, bool multichannel, lbr::Mix mix) const;
    void undo_ecs(std::span<float> pcm, unsigned frames, const lbr::DownmixCoefficients& ecs) const;
};

// One LBR programme, including unapplied tonal envelopes and filter history.
class LbrDecoder {
public:
    explicit LbrDecoder(std::optional<unsigned> presentation = {}, lbr::Mix mix = lbr::Mix::original,
                        LbrOrder order = {}, std::optional<unsigned> lfe_bits = {});
    LbrDecoder(const LbrDecoder&);
    ~LbrDecoder();
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> access_unit);
    [[nodiscard]] DtsPcmResult decode_asset(const DtsAccessUnitResult& unit, std::span<const std::uint8_t> au, bool);
    void reset() noexcept;
    const ExssSelection& selection() const noexcept { return selection_; }
    const LbrOrder& lbr_order() const noexcept { return order_; }
    std::optional<unsigned> lfe_bits_override() const noexcept { return lfe_bits_; }
    bool embedded_six() const noexcept;

private:
    struct State;
    ExssSelection selection_;
    lbr::Mix mix_;
    LbrOrder order_;
    std::optional<unsigned> lfe_bits_;
    std::unique_ptr<State> state_;
    bool failed_{};
};

} // namespace ooa::dts
