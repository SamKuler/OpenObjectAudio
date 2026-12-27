// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "binding.hpp"

#include <map>

namespace ooa::adm_detail {

// Only the preceding snapshot can contribute live near-field filter state.
struct LiveHoaIds {
    std::map<std::string, ElementId> packs;
    std::uint64_t next = std::uint64_t{1} << 32;
};

// Total shared block records, bound slots before grouping, and block visits
// validating absolute ramps or additional HOA intervals.
struct TimelineLimits {
    std::size_t max_blocks, max_items, max_endpoint_checks;
    // Per plan: nonempty label vectors (container, string records and terminated
    // text), each present common pack (optional<string> and terminated text),
    // and each active HOA component vector (container and component records).
    std::size_t max_frame_metadata_bytes;
};

struct PlannedFrame {
    std::uint32_t sample_count{};
    std::vector<SceneElement> elements;
};

// A serial snapshot governs just one PCM interval. Its lookahead may
// change before the next snapshot takes effect.
struct TimelineWindow {
    std::int64_t begin{}, end{INT64_MAX};
};

class CompiledTimeline {
public:
    const BoundPresentation& presentation() const noexcept;
    // The window end yields {0,{}}. Starts outside the window or zero
    // capacity throw std::invalid_argument. Returned metadata owns its values.
    PlannedFrame plan_frame(std::int64_t start, std::uint32_t max_frames) const;
    // First active output speaker sample in [begin, end), or end if absent.
    std::int64_t first_active_sample(const BoundItem& item, std::int64_t begin, std::int64_t end) const;
    // Whether a bound Objects block has a nonzero diffuse.
    bool diffuse() const noexcept;

private:
    struct Data;
    std::shared_ptr<const Data> data_;
    explicit CompiledTimeline(std::shared_ptr<const Data> data) : data_(std::move(data)) {}
    friend CompiledTimeline compile_timeline(BoundPresentation&&, const TimelineLimits&, LiveHoaIds*, TimelineWindow);
};

CompiledTimeline compile_timeline(BoundPresentation&& presentation, const TimelineLimits& limits,
                                  LiveHoaIds* live = nullptr, TimelineWindow window = {});

} // namespace ooa::adm_detail
