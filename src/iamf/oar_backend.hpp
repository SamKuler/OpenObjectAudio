// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/oar_renderer.hpp"

#include <absl/base/log_severity.h>
#include <absl/log/globals.h>

#include <mutex>

namespace ooa::iamf_detail {

// libiamf also creates an OAR renderer when selecting layers for headphones.
// OBR aborts on blocks outside this range.
inline std::optional<OarDiagnostic> binaural_limits(std::uint32_t rate, std::uint32_t samples) {
    if (samples < 32 || samples > 16384)
        return OarDiagnostic{OarStatus::invalid_argument, {}, 0, "binaural rendering takes blocks of 32 to 16384 samples"};
    if (rate != 48000)
        return OarDiagnostic{OarStatus::unsupported, {}, 0, "binaural rendering takes 48 kHz, the rate of its filters"};
    return {};
}

// OBR logs every added element through Abseil at INFO level.
inline void quiet_backend_logs() {
    static std::once_flag once;
    std::call_once(once, [] { absl::SetMinLogLevel(absl::LogSeverityAtLeast::kWarning); });
}

} // namespace ooa::iamf_detail
