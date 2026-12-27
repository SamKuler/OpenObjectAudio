// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "cpe.hpp"
#include "downmix.hpp"
#include "hoa.hpp"
#include "interaction.hpp"
#include "oam.hpp"
#include <ooa/mpegh_earcon.hpp>
#include <ooa/speaker_layout.hpp>

#include <cstdint>

namespace ooa::mpegh {

struct FdResult {
    std::string_view error{};
    bool ready{}, independent{};
    std::span<float> pcm{}; // Speaker feeds first, then dry objects or ACN/N3D. Valid until the next frame.
    unsigned preroll_count{}, trim_start{}, trim_end{};
    // Input timing belongs to the AU just accepted. STFT processing can
    // deliver the previous AU or accept a fully trimmed AU.
    std::optional<unsigned> input_frames{};
    bool has_preroll_extension{}; // Input AudioPreRoll may carry zero access units.
};

// A worker handles one main programme at a time. Raw samples use an
// out-of-band configuration. MHAS carries its configuration in packets.
class FdDecoder {
public:
    enum class Mode { stereo, bed, objects, spread, group_spread, hoa, hoa_first_order, hoa_directions,
                      hoa_vectors, hoa_directions_vectors };
    // downmix_layout selects a coded matrix by its CICP target.
    explicit FdDecoder(Mode mode, std::optional<InteractionOptions> mae = {},
                       std::optional<unsigned> downmix_layout = {}, bool allow_22_2 = false,
                       bool downmix_eq = false, bool metadata_at_end = false, bool active_downmix = false,
                       bool separate_beds = false, bool bed_hoa = false)
        : mode_(mode), mae_(mae), downmix_layout_(downmix_layout),
          allow_22_2_(allow_22_2), allow_eq_(downmix_eq), metadata_at_end_(metadata_at_end),
          allow_active_(active_downmix), separate_beds_(separate_beds), bed_hoa_(bed_hoa) {}
    [[nodiscard]] auto interaction_options() const noexcept {
        auto options = mae_;
        if (options && downmix_id_) options->downmix_id = downmix_id_;
        return options;
    }
    [[nodiscard]] Interaction* interaction() noexcept { return interaction_ && !awaiting_scene_ ? &*interaction_ : nullptr; }
    [[nodiscard]] Mode mode() const noexcept { return mode_; }
    [[nodiscard]] bool accepts_hoa() const noexcept {
        return mode_ == Mode::hoa || mode_ == Mode::hoa_first_order || mode_ == Mode::hoa_directions ||
               mode_ == Mode::hoa_vectors || mode_ == Mode::hoa_directions_vectors;
    }
    [[nodiscard]] unsigned hoa_order() const noexcept { return hoa_ ? hoa_->order() : 0; }
    [[nodiscard]] unsigned object_count() const noexcept { return oam_ ? oam_->count() : 0; }
    [[nodiscard]] bool accepts_spread() const noexcept { return mode_ == Mode::spread || mode_ == Mode::group_spread; }
    [[nodiscard]] std::uint32_t uniform_spread_mask() const noexcept { return oam_ ? oam_->uniform_spread_mask() : 0; }
    [[nodiscard]] bool uniform_spread() const noexcept { return oam_ && oam_->uniform_spread(); }
    [[nodiscard]] std::span<const ObjectRamp> object_updates() const noexcept {
        return oam_ ? oam_->ramps() : std::span<const ObjectRamp>{};
    }
    [[nodiscard]] unsigned cicp_layout() const noexcept { return layout_; }
    [[nodiscard]] bool separate_beds() const noexcept { return separate_beds_; }
    [[nodiscard]] std::uint32_t bed_group_start_mask() const noexcept { return bed_group_start_mask_; }
    // Applied downmix: its ID, the source layout and the input-major gains.
    [[nodiscard]] std::optional<unsigned> downmix_id() const noexcept { return downmix_id_; }
    [[nodiscard]] std::span<const BedSpeaker> downmix_sources() const noexcept { return sources_; }
    [[nodiscard]] std::span<const float> downmix_gains() const noexcept { return gains_; }
    [[nodiscard]] const DownmixResponses& downmix_responses() const noexcept { return responses_; }
    [[nodiscard]] bool active_downmix() const noexcept { return active_; }
    [[nodiscard]] bool delayed_downmix() const noexcept { return stft_.has_value(); }
    [[nodiscard]] std::span<const std::uint32_t> cicp_speakers() const noexcept { return indices_; }
    [[nodiscard]] std::span<const SpeakerRole> speakers() const noexcept { return speakers_; }
    [[nodiscard]] unsigned channels() const noexcept {
        return static_cast<unsigned>(speakers_.size()) + (hoa_ ? hoa_->channels() : object_count());
    }
    using Bytes = std::span<const std::uint8_t>;
    [[nodiscard]] std::string_view configure(Bytes raw_config);
    [[nodiscard]] FdResult decode(Bytes raw_frame);
    [[nodiscard]] FdResult push(const MhasPacket&, std::uint64_t offset);
    // An indexed mhm1 reader has already inspected the packet in context.
    [[nodiscard]] FdResult accept(const MhasPacket&, const MpeghEvent&);
    [[nodiscard]] std::string_view finish() const noexcept;
    [[nodiscard]] FdResult drain();
    void reset() noexcept;

private:
    std::string_view set_config(Bytes bytes, const MpeghEvent&);
    std::string_view set_scene(const MpeghScene&);
    std::string_view set_downmix(Bytes bytes, const MpeghConfig&, std::vector<BedSpeaker>& bed);
    FdResult frame(Bytes bytes, const MpeghEvent&);
    FdResult filter_hops(std::span<float> input);
    MpeghStream stream_;
    MpeghEarcons earcons_;
    Mode mode_;
    std::optional<InteractionOptions> mae_;
    std::optional<unsigned> downmix_layout_, downmix_id_;
    std::vector<BedSpeaker> sources_;
    std::vector<float> gains_, mixed_;
    DownmixResponses responses_;
    std::optional<DownmixStft> stft_;
    std::vector<float> partial_mix_, pending_mae_gains_;
    FdResult pending_;
    bool allow_22_2_, allow_eq_, metadata_at_end_, allow_active_, separate_beds_, bed_hoa_, active_{}, awaiting_scene_{};
    unsigned level_{}; // Effective resource level for the current scene.
    std::optional<Interaction> interaction_;
    std::vector<std::uint8_t> scene_bytes_; // Repeated standalone ASI retains host choices.
    std::optional<ObjectMetadata> oam_;
    std::optional<HoaAmbience> hoa_;
    unsigned layout_{};
    std::uint32_t bed_group_start_mask_{};
    std::vector<std::uint32_t> indices_;
    std::vector<SpeakerRole> speakers_;
    std::optional<FdChannels> core_;
    std::vector<float> samples_;
    std::vector<std::uint8_t> config_;
    std::optional<MpeghConfig> raw_;
    std::uint64_t label_{};
    bool started_{};
};

} // namespace ooa::mpegh
