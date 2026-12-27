// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "core_span.hpp"
#include "core_subbands.hpp"
#include "xll_bed.hpp"

namespace ooa::dts {

// Synthesis and mixing advance on the ExSS clock. Wait until all active
// Core frames close, then replay the original intervals in wire order.
class CoreGroup {
    using Bytes = std::span<const std::uint8_t>;

    struct Packet {
        DtsAccessUnitResult unit;
        std::vector<std::uint8_t> bytes;
    };
    struct Window {
        unsigned id, first, count;
        DtsFrame frame;
        std::vector<std::uint8_t> data;
        std::vector<CoreBands> bands;
    };

public:
    unsigned pending(bool include_preroll = true) const noexcept {
        return static_cast<unsigned>(packets_.size()) - (include_preroll ? 0u : primed_);
    }
    unsigned delivered() const noexcept { return delivered_; }
    unsigned fallbacks() const noexcept { return fallbacks_; }
    bool mixed_profiles() const noexcept { return mixed_profiles_; }

    // mask == 0 denotes the single asset already selected by the caller.
    template<class Decode>
    DtsPcmResult decode(DtsAccessUnitResult& unit, Bytes bytes, unsigned mask, bool preroll, Decode interval) {
        fallbacks_ = 0;
        mixed_profiles_ = false;
        return replay(unit, bytes, mask, preroll, [&](auto& part, Bytes packet, bool prime, DtsPcmResult& output) {
            auto pcm = interval(part, packet, prime);
            if (!pcm) {
                output = std::move(pcm);
                return false;
            }
            if (prime && !preroll) return true;
            fallbacks_ += pcm.compatibility_fallback;
            if (!output || preroll) output = std::move(pcm);
            else {
                mixed_profiles_ |= output.profile != pcm.profile;
                append(output, pcm);
                // A frame has only one label. Use the common MA bed across
                // different XLL tails, or Core if any interval fell back.
                if (mixed_profiles_)
                    output.profile = output.compatibility_fallback ? DtsPcmProfile::core : DtsPcmProfile::hd_ma;
            }
            return true;
        });
    }

    // Replay only after the last fragment arrives. A mixer can prepare all
    // intervals here and defer their PCM until its filter has enough input.
    template<class Visit>
    DtsPcmResult replay(DtsAccessUnitResult& unit, Bytes bytes, unsigned mask, bool preroll, Visit interval) {
        if (!collect(unit, bytes, mask, preroll)) return {};
        DtsPcmResult output;
        if (packets_.empty()) {
            interval(unit, bytes, preroll, output);
            return output;
        }
        delivered_ = pending(false);
        try {
            for (index_ = 0; index_ < packets_.size(); ++index_) {
                auto& packet = packets_[index_];
                // Only an external primary can accompany the split assets.
                auto& frame = packet.unit.core;
                if (packet.unit.has_core()) frame.bytes = Bytes(packet.bytes).first(frame.frame_bytes);
                if (!interval(packet.unit, packet.bytes, index_ < primed_, output)) {
                    // A physical AU's local offset cannot be applied to
                    // the group origin, especially after partial preroll.
                    output.error_offset = 0;
                    break;
                }
            }
        } catch (std::string_view error) {
            // After collection, failures refer to the assembled group.
            // Leave no pending fragments in the source position report.
            output = packet_failure(error);
        }
        primed_ = 0;
        packets_.clear();
        windows_.clear();
        return output;
    }

    bool independent_start(const DtsAccessUnitResult& unit) const noexcept;

    // Bind the interval before checking extension clocks or selecting a
    // residual reference. Decode the entire predictor window exactly once.
    CoreBands slice(DtsAccessUnitResult& unit, CoreSubbands& decoder);
    static void append(DtsPcmResult& output, const DtsPcmResult& part);

private:
    bool collect(const DtsAccessUnitResult& unit, Bytes bytes, unsigned mask, bool preroll);
    std::vector<CoreSpan> spans_;
    std::vector<Packet> packets_;
    std::vector<Window> windows_;
    unsigned index_{}, delivered_{}, primed_{}, fallbacks_{};
    bool mixed_profiles_{};
};

} // namespace ooa::dts
