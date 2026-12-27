// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ace_lfe.hpp"
#include "ace_layout.hpp"
#include "ace_stream.hpp"
#include <ooa/dts_uhd_probe.hpp>
#include <ooa/dts_uhd_objects.hpp>
#include <functional>
#include <memory>
#include <optional>
#include <ooa/speaker_layout.hpp>
#include <vector>

namespace ooa::dts::ace {

// TS 103 491 Annex F.2: one full channel mix, up to nine full-range
// channels plus a single LFE. Stream order and speaker order are separate.
struct Format {
    unsigned rate{}, lfe{}, mono{}, stereo{}, streamset_id{};
    std::uint32_t activity_mask{}; // Table 7-28. A replacement set can arrive between metadata updates.
    bool deemphasis{}, compact{};
    std::array<unsigned, 9> bands{};
    std::shared_ptr<const DtsUhdStaticMetadata> static_metadata;
    double object_gain{1.0}; // Linear playback gain for the complete mix, including LFE.
    std::shared_ptr<const DtsUhdRem> rem;
    std::optional<unsigned> smoothing_code; // Explicit five-bit value, including zero.
    unsigned streams() const { return mono + stereo; } // Spectral payloads only.
    unsigned full_band_channels() const { return mono + 2 * stereo; }
    unsigned channels() const { return lfe + full_band_channels(); }
    bool compatible_grouping(const Format& previous, LayoutHint hint) const;
};

struct Packet {
    Format format;
    SpeakerLayout layout;
    // A different stream set starts with its own complete speaker declaration.
    bool replaces_layout{};
    unsigned header_bytes{}, padding{};
    Bytes lfe;
    std::array<Bytes, 9> payloads{};
};

Packet parse_packet(const DtsUhdFrame& frame, Bytes unit, const Format& previous, LayoutHint hint = {});

// Full-range streams with coded bands in a single AU or an accumulated run.
struct AllocationStats {
    std::array<std::uint64_t, 6> models{};
    std::uint64_t streams_with_spare_bytes{};
    std::uint64_t nonzero_spare_streams{};
    std::uint64_t over_budget_streams{};
    unsigned max_spare_bits{};
    int max_deficit_bits{};
    AllocationStats& operator+=(const AllocationStats& other);
};

// Where the most recent decode stopped inside a full-range stream payload.
struct StreamFailure {
    unsigned stream{}, bit{};
};

class Decoder {
public:
    // Called once per full-range stream after it decoded, for diagnostics.
    using Observer = std::function<void(unsigned stream, const Stream&, const StreamTrace&)>;
private:
    struct Lane {
        Stream previous;
        Synthesis synthesis;
    };
    Format format_{};
    SpeakerLayout layout_;
    LfeState bass_{};
    std::vector<Lane> lanes_;
    std::vector<Plane> output_;
    DecodeOptions options_;
    AllocationStats stats_;
    std::optional<StreamFailure> failure_;
    void finish_set();
    std::span<const Plane> pcm();
public:
    explicit Decoder(DecodeOptions options = {}) : options_(options) {}
    // One lookahead AU. Output borrows decoder storage until the next
    // operation. A failed decode terminates this stream.
    std::span<const Plane> decode(const Packet&, bool sync, const Observer& observe = {});
    std::span<const Plane> finish();
    const Format& format() const noexcept { return format_; }
    // Statistics belong to the most recent input, one AU ahead of its PCM.
    const AllocationStats& allocation_stats() const noexcept { return stats_; }
    // Set when a full-range stream payload failed to decode.
    const std::optional<StreamFailure>& failure() const noexcept { return failure_; }
};

} // namespace ooa::dts::ace
