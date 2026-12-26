// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/oamd.hpp>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::ac4 {

struct ObjectUpdate {
    unsigned signal_index{}, sample_offset{}, ramp_samples{};
    bool active{};
    double gain{}, priority{}; // Linear amplitude and normalized priority.
    double x{}, y{}, z{}; // Left to right, front to back, floor to ceiling.
    unsigned zone_mask{}; // Table 104 zone constraint code.
    bool elevation{true}, snap{};
    double divergence{}; // Tables 109–111, before snap or room-boundary limiting.
    std::array<double, 3> width{}; // Normalized X, Y, Z. Radial width sets all three.
    double screen_factor{}, depth_exponent{}, distance_factor{}; // Zero when absent, +inf for infinite distance.
};

// Timing is local to one AU. A present schedule can have zero updates.
struct OamdSchedule {
    struct Time { unsigned sample, ramp; };
    std::array<Time, 7> times{};
    unsigned count{};
};

// In a group containing only A-JOC, the separate substream carries
// common data and optional group timing. Both sets of properties are in-band.
[[nodiscard]] std::optional<OamdSchedule> read_ajoc_group_timing(std::span<const std::uint8_t> data,
                                                                unsigned frame_samples, bool iframe_global,
                                                                bool bind_bed = false);

// One non-alternative object group. The clock
// is the output PCM clock for this AU. Updates are ordered by sample,
// then signal index. A global I-frame needs an update per object.
class OamdState {
public:
    // Reset prediction without changing the host's requested properties.
    void reset_history() noexcept { previous_.clear(); }
    void set_bind_zones(bool enabled) noexcept { bind_zones_ = enabled; }
    void set_bind_divergence(bool enabled) noexcept { bind_divergence_ = enabled; }
    void set_bind_width(bool enabled) noexcept { bind_width_ = enabled; }
    void set_bind_anchors(bool enabled) noexcept { bind_anchors_ = enabled; }
    // lfe marks the coded position of an explicit LFE (b_lfe, no render
    // fields). Optional direct slots cover the complete group in this
    // same order, before the host moves a dedicated LFE to signal 0.
    [[nodiscard]] std::vector<ObjectUpdate> decode(std::span<const std::uint8_t> data, unsigned objects,
                                                   bool independent, unsigned frame_samples, bool iframe_global,
                                                   std::optional<unsigned> lfe = std::nullopt,
                                                   std::span<const OamdSlot> slots = {});
    // The optional LFE and any bed/ISF inputs precede first_dynamic.
    // Only the timing of this AU can be shared with the full reconstruction.
    [[nodiscard]] std::vector<ObjectUpdate> decode_downmix(BitReader& bits, unsigned objects, bool independent,
                                                          unsigned frame_samples, bool iframe_global,
                                                          unsigned first_dynamic, OamdSchedule& schedule,
                                                          const std::optional<OamdSchedule>& group = std::nullopt);
    // Start at b_umx_timing in the full decode portion of audio_data_ajoc().
    [[nodiscard]] std::vector<ObjectUpdate> decode_upmix(BitReader& bits, unsigned objects,
                                                        bool independent, unsigned frame_samples,
                                                        bool iframe_global, unsigned first_dynamic,
                                                        const OamdSchedule* downmix = nullptr,
                                                        const std::optional<OamdSchedule>& group = std::nullopt);

private:
    enum class Source { separate, downmix, upmix };
    std::vector<ObjectUpdate> decode_blocks(BitReader& bits, unsigned objects, bool independent,
                                           const OamdSchedule& schedule, Source source,
                                           std::optional<unsigned> lfe, unsigned first_dynamic,
                                           std::span<const OamdSlot> slots = {});
    std::vector<ObjectUpdate> previous_;
    bool bind_zones_{};
    bool bind_divergence_{};
    bool bind_width_{};
    bool bind_anchors_{};
};

} // namespace ooa::ac4
