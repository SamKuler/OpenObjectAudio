// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "metadata.hpp"
#include "dts_hd_input.hpp"
#include "../container/pcm_edits.hpp"
#include "../dts/uhd_mp4.hpp"
#include <array>
#include <functional>

namespace cli {
std::optional<ooa::dts::UhdTrackType> raw_dts_uhd(const std::filesystem::path &path);
bool dts_hd_expanded_sources(const ooa_api_v1 &api);
bool dts_exss_mix_resample(const ooa_api_v1 &api);
using DtsMovie = ooa::dts::Mp4File;
using DtsTrack = ooa::dts::Mp4Track;
DtsMovie dts_movie(const std::filesystem::path &path, ooa::dts::UhdTrackType type);
void dts_tracks(const ooa_api_v1 &api, const std::filesystem::path &path, const DtsMovie &movie,
                const std::vector<json::object> &other_tracks);
const DtsTrack &dts_track(const DtsMovie &movie, std::optional<unsigned> stream);
ooa::mp4::PcmTimeline dts_timeline(const DtsTrack &track, uint32_t movie_clock);

struct DtsHdProfile {
    const char *option, *codec, *name;
    uint32_t abi_minor, query_flag, presentation;
    DtsHdKind kind{dts_hd_kind(presentation)};
};

inline constexpr std::array dts_drc_names{"off", "low", "medium", "high"};

struct DtsPanner {
    const char *name;
    uint32_t render_flag, abi_minor;
};

struct DtsOptions : DtsHdPlayback {
    const DtsHdProfile *hd{}; // Null selects DTS-UHD.
    unsigned lbr_lfe_bits{}; // Zero follows the LBR initialization.
    std::optional<ooa_dts_ace_options> ace; // Full-channel mix.
    uint32_t ace_spectral_profile{};
    std::optional<uint32_t> uhd_presentation; // Ordinal among selectable presentations.
    bool adapt_bed{};
    const DtsPanner *panner{}; // Null keeps EAR.
    uint32_t screen_mode{OOA_ADM_SCREEN_DEFAULT};
    ooa_adm_screen screen{};
    std::vector<uint8_t> object_ids;
    std::vector<ooa_dts_uhd_adjustment> adjustments;
    ooa_dts_playback playback{};
    uint32_t source_index{}; // UHD type 7 index-width flag, zero for automatic detection.
    uint32_t new_points{}; // UHD type 7 late registration convention, zero for strict decoding.
    uint32_t bed_order{}; // UHD type 0 waveform order, zero for strict decoding.
    uint32_t scale{}; // UHD presentation scale mapping, zero for strict decoding.
    std::string ranges_file;
    std::string branch_path; // .dtshd: segments between BRANCHPT entries instead of --ranges.

    // --ranges or --branch-path: export slices through the seek index.
    bool exports_slices() const { return !ranges_file.empty() || !branch_path.empty(); }

    bool playback_enabled() const { return playback.target_known || playback.drc != OOA_DTS_DRC_OFF; }

    void configure_renderer(ooa_render_config &config) const {
        if (adapt_bed) config.required_flags |= OOA_SCENE_ADAPT_BED;
        if (panner) config.required_flags |= panner->render_flag;
        if (playback_enabled()) {
            config.required_flags |= OOA_RENDER_DTS_UHD_V1;
            config.dts_playback = playback;
        }
        config.adm_screen_mode = screen_mode;
        if (screen_mode == OOA_ADM_SCREEN_GIVEN) config.adm_screen = &screen;
    }
};

ooa_dts_config dts_reader_config(const ooa_api_v1 &api, const DtsOptions &options, const DtsTrack *track = nullptr);
json::object dts_input(const DtsTrack *track, const DtsOptions &options, uint32_t sample_rate,
                       const DtsHdInput *hd = nullptr);
json::object dts_playback_report(const ooa_render_result &result);
void render_dts_ranges(const ooa_api_v1 &api, DtsHdInput *hd, const std::filesystem::path &input,
                       const DtsTrack *track, uint32_t movie_clock, const DtsOptions &options,
                       const std::string &target, const std::string &filters,
                       const std::filesystem::path &wave, std::ostream &report);

std::span<const uint8_t> read_dts_sample(std::istream &, const DtsTrack &, size_t packet, std::span<uint8_t>);
void check_dts_sample(const ooa_api_v1 &, const DtsTrack &, const ooa_frame_info &, const ooa_dts_info &);

struct DtsTrackProbe {
    uint32_t sample_rate{}, channels{};
    bool delayed{};
    ooa_dts_info dts{};
    bool bound{};
};

// The reader owns each frame for the duration of the callback.
// An empty callback probes the selected presentation, advancing past
// initial Core-only or muted AUs until the first XLL frame is decoded.
DtsTrackProbe read_dts_scene(const ooa_api_v1 &api, const std::filesystem::path &path, uint64_t epoch, const DtsTrack *track,
                    const DtsOptions &options,
                    const std::function<void(const ooa_frame *, const ooa_frame_info &, json::object)> &consume,
                    DtsHdInput *hd = nullptr, uint64_t *probe_offset = nullptr);
} // namespace cli
