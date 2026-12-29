// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/dts_hd.hpp>

#include <optional>
#include <vector>

namespace ooa::dts {

// TS 102 114 §7.5. One asset's peak bit rate smoothing buffer. Only
// offsets and owned bytes survive a call, including in a reader snapshot.
class XllBuffer {
public:
    XllBuffer() = default;
    XllBuffer(const XllBuffer&);
    XllBuffer(XllBuffer&&) noexcept = default;
    XllBuffer& operator=(XllBuffer&&) noexcept = default;

    // Select the lossless frame due for this AU. On success the component
    // and NAVI offsets refer to the returned view until the next call.
    // An empty view schedules a Core interval or a standalone mute.
    struct Selection {
        std::span<const std::uint8_t> frame;
        bool switched;
    };
    Selection select(DtsHdAsset& asset, std::span<const std::uint8_t> exss);
    bool synced() const noexcept { return synced_; }
    bool reassembled() const noexcept { return consumed_ != 0; }
    // Bytes from the last delivered frame can still occupy the front.
    bool prefetched() const noexcept { return !delay_ && queue_.size() > consumed_; }
    bool changes_asset(unsigned id) const noexcept { return stream_ && asset_id_ != id; }

private:
    std::optional<unsigned> stream_;
    unsigned asset_id_{};
    bool synced_{};
    unsigned delay_{}, capacity_{};
    std::vector<std::uint8_t> queue_;
    std::size_t consumed_{}, partial_{};
};

} // namespace ooa::dts
