// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../dts/core_span.hpp"
#include "../dts/hd_layout.hpp"
#include <ooa/iec61937.hpp>

namespace ooa::iec {

struct CompatibleCore {
    unsigned presentation;
    dts::CoreSpan span{};
    dts::ExssStatics statics{}; // Last static directory of each ExSS layer.

    // A successful partial contribution leaves span.pending() true.
    [[nodiscard]] Iec61937Result push(std::span<const std::uint8_t> au);
    void reset() noexcept { span.reset(); statics.clear(); }
};

} // namespace ooa::iec
