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
// validating absolute ramps or additional synchronised HOA intervals.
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

class CompiledTimeline {
public:
    const BoundPresentation& presentation() const noexcept;
    // Exact EOF yields {0,{}}. A negative start, start past EOF or zero
    // capacity throws std::invalid_argument. Returned metadata owns its values.
    PlannedFrame plan_frame(std::int64_t start, std::uint32_t max_frames) const;
    // First active output speaker sample in [begin, end), or end if absent.
    std::int64_t first_active_sample(const BoundItem& item, std::int64_t begin, std::int64_t end) const;
    // Whether a bound Objects block has a nonzero diffuse.
    bool diffuse() const noexcept;

private:
    struct Data;
    std::shared_ptr<const Data> data_;
    explicit CompiledTimeline(std::shared_ptr<const Data> data) : data_(std::move(data)) {}
    friend CompiledTimeline compile_timeline(BoundPresentation&&, const TimelineLimits&, LiveHoaIds*);
};

CompiledTimeline compile_timeline(BoundPresentation&& presentation, const TimelineLimits& limits,
                                  LiveHoaIds* live = nullptr);

} // namespace ooa::adm_detail
