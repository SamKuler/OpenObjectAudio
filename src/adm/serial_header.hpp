// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "document.hpp"

#include <ooa/adm_serial.hpp>
#include <string_view>

namespace ooa::adm_detail {

// BS.2125-1 Table 9 uses RFC 4122 UUID values. Preserve the supplied
// spelling in frame headers and compare non-UUID labels literally.
bool same_serial_flow(const std::optional<std::string>& a, const std::optional<std::string>& b) noexcept;

struct SerialFrameIdentity {
    AdmSerialFrameHeader header; // Without the programme clock or transport.
    ExactSeconds start, duration;
};
// Reads one frame document's frameHeader as push() reads it. Throws XmlError.
SerialFrameIdentity read_serial_header(std::string_view text, const XmlLimits& limits);

} // namespace ooa::adm_detail
