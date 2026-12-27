// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../dts/ace.hpp"
#include <ooa/ooa.h>
#include <ooa/scene_frame.hpp>
#include <array>
#include <memory>
#include <optional>
#include <span>

namespace host {

// ACE needs one AU of lookahead. Keep the metadata of the pending PCM
// separate from the decoder's most recently consumed input.
struct AceStream {
    AceStream(const ooa_dts_ace_options& options, uint32_t flags, uint32_t mask);
    ooa_dts_ace_options options;
    uint32_t flags;
    uint32_t channel_mask;
    std::array<ooa::SpeakerRole, OOA_DTS_ACE_MAX_CHANNELS> roles{};
    std::span<const ooa::SpeakerRole> source() const noexcept { return {roles.data(), options.source_count}; }
    ooa::DtsUhdProbe probe;
    ooa::dts::ace::Decoder decoder;
    ooa::SpeakerLayout output_layout;
    std::vector<std::size_t> source_for_output;
    std::vector<ooa::SignalId> rem_inputs;
    ooa_dts_ace_info info{};
    uint32_t pending_bytes{};
    std::optional<uint64_t> pending_time_code;
    double pending_gain{1.0};
    std::shared_ptr<const ooa::DtsUhdRem> pending_rem;
    unsigned pending_smoothing{};
    bool pending_layout_change{};
    std::shared_ptr<const ooa::DtsUhdStaticMetadata> pending_static;

    void bind(const ooa::dts::ace::Packet& packet);
    bool bind_rem(const ooa::dts::ace::Packet& sync);
    void remember(const ooa::DtsUhdFrame& header, bool layout_change);
    ooa::SceneFrameResult scene(std::span<const ooa::dts::ace::Plane> pcm,
                                uint64_t epoch, int64_t sample) const;
};

} // namespace host
