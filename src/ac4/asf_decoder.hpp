// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "asf_metadata.hpp"
#include "oamd.hpp"
#include "resampler.hpp"
#include "synthesis.hpp"
#ifdef OOA_HAVE_AC4_AJOC
#include "ajoc_matrix.hpp"
#include "ajoc_qmf.hpp"
#endif
#include <ooa/ac4_probe.hpp>
#include <ooa/oamd.hpp>

#include <cstdint>
#include <deque>
#include <optional>
#include <string_view>
#include <vector>

namespace ooa::ac4 {

// Source positions of the low-frequency signals before moving them
// ahead of the full-band signals in their original relative order.
struct LfeOrder {
    std::optional<unsigned> first, second;
    bool operator==(const LfeOrder&) const = default;
    unsigned count() const noexcept { return first.has_value() + second.has_value(); }
    unsigned output(unsigned source) const noexcept;
    void reorder(std::vector<OamdSlot>& slots) const;
};

// SIMPLE/ASF. A worker supplies the validated directory and its complete
// sync frame or MP4 sample. Conversion needs the following frame's leading samples.
class AsfDecoder {
public:
    // The selected TOC index is resolved afresh on each transmission.
    struct Input {
        const Ac4Inspection& info;
        std::span<const std::uint8_t> bytes;
        unsigned index;
        bool selected;
        const Ac4Presentation& program() const { return info.programs[index]; }
    };

    struct Result {
        std::string_view error{};
        std::vector<float> pcm{}; // Interleaved. Empty during resampler or QMF priming.
        InputMetadata input{}; // From the input AU, before any frame buffering.
        std::vector<ObjectUpdate> updates{}; // Same AU as input, when OAMD binding is enabled.
        bool oamd_error{};
        unsigned decorrelators{}; // Declared in this input AU before QMF lookahead.
        std::vector<OamdSlot> slots{}; // Bound assignments, per signal of this input AU, even without updates.
        bool distribute_bed_channels{}; // Selected bed of the same input AU as slots, before PCM lookahead.
    };

    void set_allow_hfr(bool enabled) noexcept { allow_hfr_ = enabled; }
    // Accept an explicit LFE in front of direct objects (Part 2 §6.2.3.2),
    // in any one substream of the group. The output then starts with that
    // LFE (object_lfe_first), followed by the full-band objects in coded
    // order. Off by default, so existing direct-object hosts keep their
    // full-band layout.
    void set_allow_direct_lfe(bool enabled) noexcept { allow_direct_lfe_ = enabled; }
    // §6.3.2.10.6 permits a second named LFE in the same direct bed.
    void set_allow_direct_dual_lfe(bool enabled) noexcept { allow_direct_dual_lfe_ = enabled; }
    void set_allow_wide_objects(bool enabled) noexcept { allow_wide_objects_ = enabled; }
    // With bind_slots, preserve the distribution flag for hosts using
    // one speaker per logical role (TS 103 448 §5.2.5, Table 6).
    void set_allow_distributed_beds(bool enabled) noexcept { allow_distributed_beds_ = enabled; }
    [[nodiscard]] bool assembling() const noexcept {
#ifdef OOA_HAVE_AC4_AJOC
        if (!main_groups_.empty()) return main_groups_.front().fragments_.has_value();
#endif
        return fragments_.has_value();
    }
    [[nodiscard]] unsigned rate_fraction() const noexcept { return fraction_; }
    [[nodiscard]] unsigned transmission_index() const noexcept { return transmission_index_; }
    void set_bind_zones(bool enabled) noexcept {
        oamd_.set_bind_zones(enabled);
#ifdef OOA_HAVE_AC4_AJOC
        downmix_oamd_.set_bind_zones(enabled);
#endif
    }
    void set_bind_divergence(bool enabled) noexcept {
        oamd_.set_bind_divergence(enabled);
#ifdef OOA_HAVE_AC4_AJOC
        downmix_oamd_.set_bind_divergence(enabled);
#endif
    }
    void set_bind_width(bool enabled) noexcept {
        oamd_.set_bind_width(enabled);
#ifdef OOA_HAVE_AC4_AJOC
        downmix_oamd_.set_bind_width(enabled);
#endif
    }
    void set_bind_anchors(bool enabled) noexcept {
        oamd_.set_bind_anchors(enabled);
#ifdef OOA_HAVE_AC4_AJOC
        downmix_oamd_.set_bind_anchors(enabled);
#endif
    }
    // Full parses the downmix for prediction only. Implicit defaults
    // belong to the selected output, just like explicit controls.
    void set_trim_target(TrimTarget target, bool adaptive_core) noexcept {
#ifdef OOA_HAVE_AC4_AJOC
        if (adaptive_core) return downmix_oamd_.set_trim_target(target);
#else
        (void)adaptive_core;
#endif
        oamd_.set_trim_target(target);
    }
    [[nodiscard]] Result decode(const Input& input, bool multichannel = true, bool seven_channel = true);
    // Decode one channel group of a version-1 presentation with several
    // substream groups (Part 2 table 53). position indexes the presentation's
    // groups. The caller supplies the combined layout for the presentation
    // substream (§6.3.3.1.27), independently of this group's own layout.
    void select_group(unsigned position, unsigned mode, unsigned channels) noexcept {
        group_ = position;
        shape_ = Ac4Audio{.channel_mode = mode, .channel_count = channels};
    }
    // Direct objects in substream declaration order. With bound OAMD,
    // bind_slots also accepts explicit beds and ISF. Dedicated LFEs
    // precede the full-band signals in LFE, LFE2 order.
    // Select the IMDCT or shared object QMF clock for the whole stream.
    [[nodiscard]] Result decode_objects(const Input& input, bool bind_oamd = false, bool direct_qmf = false,
                                        bool bind_slots = false);
    // Part 2 static downmix only. The 5.X output is channel-based.
    [[nodiscard]] Result decode_ajoc_core(const Input& input);
    static constexpr unsigned object_lfe_first = UINT32_MAX - 1;
    static constexpr unsigned object_dual_lfe_first = UINT32_MAX - 2;
#ifdef OOA_HAVE_AC4_AJOC
    // Part 2 Tables 53–55. Main programme in presentation order, with
    // group gains applied to the aligned signals before rendering.
    // The grouped profile also binds channels as fixed speaker slots
    // and accepts programmes with direct objects and no A-JOC.
    [[nodiscard]] Result decode_main(const Input& input, bool grouped_channels);
    // Core binds the first OAMD portion. More than three full-band
    // signals require the caller to select the matrix input order (Qin).
    // bind_slots adds the static prefix and identifies all signals, LFE first.
    [[nodiscard]] Result decode_ajoc_adaptive_core(const Input& input, bool qin_order = false,
                                                  bool bind_slots = false);
    // Reconstructed signals with in-band updates. Select either static
    // or adaptive downmix for the stream. Wet processing is independent.
    // bind_slots exports the second assignment in reconstruction row order,
    // preceded by any separate LFE, regardless of the Core assignment.
    [[nodiscard]] Result decode_ajoc_objects(const Input& input, bool allow_wet = false, bool adaptive = false,
                                             bool bind_slots = false);
#endif
    [[nodiscard]] std::vector<float> finish();
    [[nodiscard]] unsigned sample_rate() const noexcept { return rate_; }
    [[nodiscard]] unsigned frame_rate_index() const noexcept { return index_; }
    [[nodiscard]] unsigned channels() const noexcept { return channels_; }
    [[nodiscard]] unsigned object_count() const noexcept { return objects_; }
    [[nodiscard]] unsigned lookahead() const noexcept { return lookahead_; }
    [[nodiscard]] unsigned channel_mode() const noexcept { return mode_; }
    [[nodiscard]] std::uint64_t channel_signal_mask() const noexcept;

private:
    enum class Output { channels, channels_qmf, signals, bound, signals_qmf, bound_qmf,
                        ajoc_core, ajoc_objects, ajoc_wet };
    Result decode_channels(const Input& input, Output output, bool multichannel, bool seven_channel);
    static bool binds_direct(Output output) {
        return output == Output::bound || output == Output::bound_qmf;
    }
    static bool reconstructs(Output output) {
        return output == Output::ajoc_objects || output == Output::ajoc_wet;
    }
    enum class Downmix { fixed, adaptive, signalled };
    Result decode_part2(const Input& input, Output output, bool bind_slots = false,
                        Downmix downmix = Downmix::fixed, bool qin_order = false);
    // One coded element and its trailing metadata per audio substream,
    // in the group's declaration order (Part 2 §6.3.9.5).
    struct Coded {
        std::span<const std::uint8_t> audio, metadata;
    };
    struct Payload {
        std::vector<Coded> lanes;
        std::span<const std::uint8_t> presentation, oamd;
        bool size_present;
        unsigned second_sequence, last_sequence;
        OamdGroup common;
    };
    struct Fragments {
        Ac4Frame frame;
        Ac4Presentation program;
        Ac4Group group;
        OamdGroup common;
        std::vector<std::uint8_t> presentation, oamd;
        // One assembler per declared audio substream. Each follows its
        // physical slot, so a slot change inside a unit is refused.
        std::vector<Ac4Assembler> audio;
    };
    Result submit(const Input& input, const Ac4Group& group, Output output,
                  const std::vector<OamdSlot>& slots = {});
    Result decode_audio(const Ac4Frame& transport, const Ac4Presentation& program,
                        const Ac4Group& group, Output output, Payload data, std::span<const OamdSlot> direct_slots);
    std::optional<Fragments> fragments_;
    struct Lane {
        std::optional<unsigned> substream;
        unsigned version{};
        std::uint8_t downmix_static_count{}; // Selects the Core OAMD prediction syntax.
        std::optional<bool> static_downmix; // Absent for direct and channel substreams.
        bool operator==(const Lane&) const = default;
    };
    struct Source {
        std::optional<unsigned> id, presentation, oamd;
        std::vector<Lane> audio; // Declaration order.
    };
    Source source_;
    std::optional<unsigned> group_;
    // Presentation layout of the frame being decoded, when group_ is set.
    std::optional<Ac4Audio> shape_;
    unsigned substream_groups_{1};
    unsigned fraction_{1}, transmission_index_{};
    bool allow_hfr_{};
    bool allow_direct_lfe_{};
    bool allow_direct_dual_lfe_{};
    bool allow_wide_objects_{};
    bool allow_distributed_beds_{};
    std::vector<Synthesis> transforms_;
    FrameClock clock_;
    ToolConfig config_;
    // Audio tools of the second and later substreams. The presentation
    // DRC and the first substream stay in config_.
    std::vector<ToolConfig> lane_configs_;
    std::vector<unsigned> widths_; // Coded signals per substream in the current segment.
    LfeOrder lfe_; // Direct transform, substream QMF or programme order before reordering.
    std::vector<OamdSlot> bound_slots_; // Coded identities for one continuous segment.
    OamdState oamd_;
    std::optional<Resampler> resampler_;
#ifdef OOA_HAVE_AC4_AJOC
    // In a main programme, each group owns its assemblers and predictors.
    // Only the first group reads the presentation and its gain list.
    enum class Coding { channels, direct, ajoc };
    std::vector<AsfDecoder> main_groups_;
    std::vector<Coding> main_coding_;
    std::deque<std::vector<double>> main_gains_;
    std::vector<float> join_main(std::span<std::vector<float>> groups);
    void close_main_segment();
    OamdState downmix_oamd_;
    struct AjocLane {
        OamdState downmix, upmix;
        AjocState matrix;
        unsigned dialogue_objects{};
    };
    std::vector<AjocLane> ajoc_;
    // Each A-JOC lane owns a matrix and wet filters. Direct lanes
    // bypass the matrix and share one bank in direct-only groups.
    std::vector<AjocQmf> qmf_;
    std::vector<float> filter(std::span<const float> input, std::span<AjocFrame> controls = {},
                              const FrameClock::Interval* interval = nullptr);
    // A splice can complete up to three old intervals at once. Feed
    // these out while the fresh analysis bank is being primed.
    std::vector<std::vector<float>> closing_;
    void close_segment();
    std::vector<float> take_closing();
#endif
    unsigned rate_{}, index_{}, sequence_{}, mode_{}, channels_{}, objects_{}, lookahead_{};
};

} // namespace ooa::ac4
