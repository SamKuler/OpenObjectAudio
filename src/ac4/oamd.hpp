// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../oamd_trim.hpp"
#include "screen.hpp"
#include "snap.hpp"
#include <ooa/ac4_probe.hpp>
#include <ooa/bit_reader.hpp>
#include <ooa/oamd.hpp>
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::ac4 {

struct TrimTarget {
    detail::TrimLayout layout;
    std::span<const SnapSpeaker> grid; // Owned by the reader.
    std::optional<PlaybackScreen> screen;
};

struct ObjectUpdate {
    unsigned signal_index{}, sample_offset{}, ramp_samples{};
    bool active{};
    double gain{}, priority{}; // Linear amplitude and normalized priority.
    double x{}, y{}, z{}; // Left to right, front to back, floor to ceiling.
    unsigned zone_mask{}; // Table 104 zone constraint code.
    bool elevation{true}, snap{};
    bool trim_disabled{}; // Per-update override in add_per_object_md.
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

// Table 7. Timing and common data may occur independently. Only
// explicit declarations can conflict with a second metadata source.
struct OamdGroup {
    std::optional<OamdSchedule> timing;
    std::optional<bool> distribute_bed_channels;
    Ac4OamdControl control{};
};

[[nodiscard]] OamdGroup read_ajoc_group(BitReader& bits, unsigned frame_samples,
                                        bool iframe_global, bool reject_distribution);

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
    void set_trim_target(TrimTarget target) noexcept { trim_target_ = target; }
    // lfe and slots follow the group's OAMD order. The bed declaration
    // distinguishes a static LFE from a dynamic group's dedicated LFE.
    // Distributed beds require a consumer for the signalled flag.
    [[nodiscard]] std::vector<ObjectUpdate> decode(std::span<const std::uint8_t> data, unsigned objects,
                                                   bool independent, unsigned frame_samples, bool iframe_global,
                                                   std::optional<unsigned> lfe = std::nullopt,
                                                   std::span<const OamdSlot> slots = {}, bool bind_bed = false,
                                                   bool* distribute_bed_channels = nullptr);
    // §6.2.8.4. After merging the group header with A-JOC common
    // data, only directly coded objects have blocks in this substream.
    [[nodiscard]] std::vector<ObjectUpdate> decode_group_objects(BitReader& bits, const OamdGroup& common,
                                                                const Ac4Group& group, std::span<const OamdSlot> slots);
    // The optional LFE and any bed/ISF inputs precede first_dynamic.
    // A Full decode parses this portion for timing and syntax only.
    [[nodiscard]] std::vector<ObjectUpdate> decode_downmix(BitReader& bits, unsigned objects, bool independent,
                                                          unsigned frame_samples, bool iframe_global,
                                                          unsigned first_dynamic, OamdSchedule& schedule,
                                                          const std::optional<OamdSchedule>& group = std::nullopt,
                                                          Ac4OamdControl control = {});
    // Start at b_umx_timing in the full decode portion of audio_data_ajoc().
    [[nodiscard]] std::vector<ObjectUpdate> decode_upmix(BitReader& bits, unsigned objects,
                                                        bool independent, unsigned frame_samples,
                                                        bool iframe_global, unsigned first_dynamic,
                                                        const OamdSchedule* downmix = nullptr,
                                                        const std::optional<OamdSchedule>& group = std::nullopt,
                                                        Ac4OamdControl control = {});

private:
    enum class Source { separate, downmix, upmix };
    std::vector<ObjectUpdate> decode_blocks(BitReader& bits, unsigned objects, bool independent,
                                           const OamdSchedule& schedule, Source source,
                                           Ac4OamdControl control, std::optional<unsigned> lfe, unsigned first_dynamic,
                                           std::span<const OamdSlot> slots = {},
                                           std::span<const unsigned> positions = {});
    std::vector<ObjectUpdate> previous_;
    std::optional<TrimTarget> trim_target_;
    bool bind_zones_{};
    bool bind_divergence_{};
    bool bind_width_{};
    bool bind_anchors_{};
};

} // namespace ooa::ac4
