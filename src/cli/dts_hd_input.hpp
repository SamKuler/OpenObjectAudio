// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "mp4_edits.hpp"
#include "timed_audio.hpp"
#include "../dts/hd_file.hpp"

#include <ooa/ooa.h>
#include <deque>
#include <vector>

namespace ooa { class DtsHdSeekIndex; }

namespace cli {

enum class DtsHdKind { objects, hra, express, xll, core, dual_mono, es, x96, ma, fixed_heights, mix, pending_xll,
                       pending_core, directory, native_auto };

constexpr DtsHdKind dts_hd_kind(uint32_t profile) {
    using enum DtsHdKind;
    switch (profile) {
    case OOA_DTS_HD_MODE1_V1:
    case OOA_DTS_HD_OBJECTS_V1:
    case OOA_DTS_NATIVE_HD_OBJECTS_V1: return objects;
    case OOA_DTS_NATIVE_AUTO_V1: return native_auto;
    case OOA_DTS_NATIVE_CORE_V1: return core;
    case OOA_DTS_NATIVE_MONO_A_V1:
    case OOA_DTS_NATIVE_MONO_B_V1: return dual_mono;
    case OOA_DTS_NATIVE_ES_V1: return es;
    case OOA_DTS_NATIVE_96_24_V1: return x96;
    case OOA_DTS_NATIVE_HRA_V1: return hra;
    case OOA_DTS_NATIVE_EXPRESS_V1:
    case OOA_DTS_NATIVE_EXPRESS_STEREO_V1: return express;
    case OOA_DTS_NATIVE_XLL_V1: return xll;
    case OOA_DTS_NATIVE_XLL_CORE_V1: return ma;
    case OOA_DTS_NATIVE_FIXED_HEIGHTS_V1: return fixed_heights;
    case OOA_DTS_NATIVE_EXSS_MIX_V1: return mix;
    default: throw std::invalid_argument("expected a DTS-HD profile");
    }
}

constexpr bool supports_xll_start(DtsHdKind kind) {
    using enum DtsHdKind;
    return kind == native_auto || kind == ma || kind == fixed_heights || kind == objects || kind == mix;
}

struct DtsXllStart;

// TS 102 114 E.2. A multi-asset sample entry describes the first coded
// asset even when the selected programme uses a different PCM clock.
struct DtsSampleEntry {
    unsigned rate, construction, groups;
    bool multiple;
};

// Timing comes from the coded AU, independently of the requested reader.
// A multi-asset directory uses ExSS ticks until a presentation is selected.
// Zero rate and frames indicate inherited ExSS static fields.
struct DtsHdUnit {
    size_t bytes;
    unsigned rate, frames, channels;
    DtsHdKind kind;
    bool buffered_xll{};
    unsigned presentations{}, channel_mask{};
    bool core_clock{}; // Standalone Core can terminate between two ordinary AU boundaries.
    unsigned core_rate{}, core_frames{}, construction{};
    unsigned asset_index{}, asset_mask{};
    std::optional<DtsSampleEntry> directory_entry{};
    bool split_core{}, incompatible_core{}, mix_preroll{};
    unsigned pending_mix_cores{};
    bool requires_presentation() const { return directory_entry.has_value(); }
    bool needs_core_clock(DtsHdKind selected) const {
        return split_core && (construction == 20 || construction == 21) &&
               (selected == DtsHdKind::core || selected == DtsHdKind::dual_mono);
    }
    bool needs_mix_preroll(const std::filesystem::path &path, std::optional<unsigned> stream) const;
    void resolve_core(const std::filesystem::path &path, std::optional<unsigned> stream,
                      std::optional<unsigned> presentation, DtsHdKind selected);
    bool needs_xll_preroll(DtsHdKind selected, const DtsXllStart *start = nullptr) const;
    unsigned samples_at(unsigned rate, unsigned nominal) const;
    unsigned output_rate(DtsHdKind selected) const {
        if (selected == DtsHdKind::x96 && construction == 16) return 2 * core_rate;
        return core_rate && (selected == DtsHdKind::core || selected == DtsHdKind::es) ? core_rate : rate;
    }
};
DtsHdUnit dts_hd_unit(std::span<const uint8_t> bytes, std::optional<unsigned> presentation = {});
// Resolve AMODE and the compatible sample rate only after the entire
// embedded Core has arrived. Keep the playback cursor at its first AU.
struct DtsCoreFormat {
    unsigned rate;
    DtsHdKind kind;
    bool xll_preroll;
};
DtsCoreFormat first_core_format(const std::filesystem::path &path, std::optional<unsigned> stream,
                                std::optional<unsigned> presentation, std::optional<unsigned> mix_asset = {});
// Measure the prefix on the lossless clock, before edits. An edit can
// already exclude every compatible-only sample from the presentation.
struct DtsXllStart {
    DtsHdKind kind{};
    uint64_t units{}, bytes{};
    int64_t samples{};
    bool audible{}, inside_core{};
};
// An XLL start needs all active assets on the same AU. A catalogue
// probe can confirm the first delivery of each asset on different AUs.
enum class DtsXllGoal { common_start, per_asset };

// For optional preroll, return an empty prefix if the next waiting AU
// would consume more than max_preroll samples on the output clock.
DtsXllStart first_xll_presentation(const std::filesystem::path &path, std::optional<unsigned> stream,
                                   std::optional<unsigned> presentation, DtsHdKind kind,
                                   DtsXllGoal goal = DtsXllGoal::common_start,
                                   std::optional<int64_t> max_preroll = {});

unsigned dts_group_aus(const ooa_api_v1 &api, const ooa_dts_info &dts);
std::optional<unsigned> dts_mix_lookahead(const ooa_api_v1 &api, const ooa_dts_info &dts);

Window hd_file_window(const ooa::dts::HdFilePresentation &file, unsigned rate);
void check_hd_file_frame(const ooa::dts::HdFilePresentation &file, const ooa_frame_info &frame, unsigned aus);

// BRANCHPT entries name positions on the original clock. Project each
// endpoint before removing the encoder delay and any XLL preroll.
struct DtsBranchTimeline {
    const ooa::dts::HdFilePresentation &timing;
    std::span<const ooa::dts::HdBranchPoint> points;
    unsigned rate;
    Window cut;
    int64_t preroll;

    Window indexed_window() const { return {cut.begin - preroll, cut.end - preroll}; }
    uint64_t length() const { return cut.end - cut.begin; }
    uint64_t locate(unsigned entry) const;
};

struct DtsHdPlayback {
    std::optional<ooa::dts::HdFile> hd_file;
    unsigned file_rate{};
    bool start_at_xll{};
    DtsXllStart xll_start;
    std::optional<unsigned> exss_presentation;
    std::optional<unsigned> mix_drc_percent;
    std::vector<ooa::dts::HdBranchPoint> branch_points;
    uint64_t interval{24000};
    size_t max_checkpoints{128};

    const ooa::dts::HdFilePresentation &file_presentation() const {
        return hd_file->presentations[exss_presentation.value_or(0)];
    }

    DtsHdUnit select_hd_file(std::span<const uint8_t> first);
    void prepare_hd_file(const std::filesystem::path &path, DtsHdUnit &unit, DtsHdKind kind,
                         bool catalogue = false, DtsXllStart start = {});
    DtsBranchTimeline timeline() const;
    ooa_dts_config hd_reader(uint32_t profile, bool resample_mix) const;
    ooa::DtsHdSeekIndex index_raw_hd(const ooa_api_v1 &api, std::ifstream &source,
                                    const std::filesystem::path &path, const ooa_dts_config &reader,
                                    ooa_render_config config, std::optional<unsigned> *mix_lookahead = nullptr) const;
};

void read_dts_at(std::ifstream &source, uint64_t offset, std::span<uint8_t> bytes);

// The demuxer counts complete AUs before distributing Matroska padding.
// The scene reader consumes one AU at a time, keeping the packet location
// separate from the byte-stream and PCM clocks.
class DtsHdInput {
  public:
    DtsHdInput(const std::filesystem::path &path, std::optional<unsigned> stream,
               std::optional<unsigned> presentation = {}, std::optional<DtsHdKind> selected = {});
    unsigned sample_rate() const { return input_.sample_rate(); }
    bool needs_xll_preroll(DtsHdKind selected, const DtsXllStart *start = nullptr) const {
        return initial_.needs_xll_preroll(selected, start);
    }
    std::span<const uint8_t> next();
    const TimedAudioInput &container() const { return input_; }
    uint64_t packet_count() const { return packets_; }
    size_t packet_offset() const { return offset_; }
    uint64_t source_offset() const;
    // Catalogue probes can retry the same AU with another reader.
    std::span<const uint8_t> retry();
    struct Origin {
        uint64_t source, packet, offset;
        int64_t position;
        std::optional<int64_t> pts;
    };
    // Queue each regular AU. A frame can consume several AUs and arrive
    // while the decoder owns the following group, or during drain.
    void queue_current();
    Origin deliver(const ooa_frame_info &info, unsigned aus, bool probe_clock = false);
    std::optional<uint64_t> map_byte(uint64_t byte) const;
    const std::vector<Window> &windows() const { return windows_; }

  private:
    struct PacketCounter;
    struct Interval {
        unsigned bytes, frames;
    };
    struct Pending {
        Origin origin;
        uint64_t byte;
        unsigned frames;
        std::vector<Window> windows;
    };
    DtsHdUnit initial_{};
    unsigned frames_{};
    std::deque<Interval> intervals_;
    std::deque<Pending> pending_;
    TimedAudioInput input_;
    std::span<const uint8_t> packet_, remaining_;
    size_t offset_{};
    uint64_t packets_{}, elementary_{};
    int64_t samples_{};
    std::vector<Window> windows_;
};

} // namespace cli
