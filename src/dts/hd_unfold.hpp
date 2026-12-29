// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hd_layout.hpp"
#include "hd_objects.hpp"
#include "height.hpp"
#include <ooa/dts_decoder.hpp>
#include <optional>

namespace ooa::dts {

struct HdExtension {
    HeightResult fixed;
    std::optional<HdObjects> points;
};

// Preserve the reference layout, stream identity and positional ramps
// across the lossless frames selected by the XLL smoothing buffer.
class HdUnfold {
public:
    [[nodiscard]] std::optional<DtsPcmResult> prepare(const DtsAccessUnitResult& unit,
        std::span<const std::uint8_t> exss, const HdLayout& layout, DtsPresentation presentation,
        HdExtension& extension);
    [[nodiscard]] DtsPcmResult apply(DtsPcmResult bed, const DtsAccessUnitResult& unit,
                                    const HdExtension& extension);
    bool has_reference() const noexcept { return reference_channels != 0; }

private:
    using PositionGains = std::array<std::optional<std::array<double, 8>>, HdObjects::max_points>;
    bool separate_channel(DtsPcmResult&, unsigned dest, unsigned column, std::optional<unsigned> top,
                          const HdExtension&) const;
    unsigned reference_channels{}, stream_id{}, asset_id{};
    bool started{}, independent_modes{};
    PositionGains previous_position{};
};

} // namespace ooa::dts
