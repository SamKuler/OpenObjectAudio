// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "core_lfe.hpp"
#include "core_group.hpp"
#include "core_synthesis.hpp"
#include "xll_bed.hpp"
#include "hd_unfold.hpp"

namespace ooa::dts {

// Serial decoder for one continuous programme. A change in Core channel
// arrangement or sample clock requires a reset, including during preroll.
class CoreDecoder {
public:
    enum class Output { core, xll, fixed_heights, objects, x96, es, hra, mono_a, mono_b, matrix_input };
    explicit CoreDecoder(Output output = Output::core, core::JointCoding coding = core::JointCoding::automatic,
                         std::optional<unsigned> presentation = {})
        : output_(output), selection_{presentation}, subbands_(coding) {}
    const ExssSelection& selection() const noexcept { return selection_; }
    unsigned pending_core_aus(bool include_preroll = true) const noexcept {
        return span_.count() + group_.pending(include_preroll);
    }
    bool needs_complete_preroll() const noexcept { return span_.pending(); }
    unsigned exss_core_aus() const noexcept { return core_aus_ + group_.delivered(); }
    unsigned grouped_fallback_aus() const noexcept { return group_.fallbacks(); }
    const DtsDrc& drc() const noexcept { return drc_; }
    std::optional<unsigned> es_downmix_index() const noexcept { return es_downmix_index_; }
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> access_unit, bool preroll = false);
    [[nodiscard]] DtsPcmResult decode_asset(DtsAccessUnitResult& unit, std::span<const std::uint8_t> au, bool preroll,
                                            CoreGroup* group = nullptr);
    bool waiting_for_xll() const noexcept { return bed_.waiting(); }
    const HdLayout& xll_layout() const noexcept { return bed_.layout(); }
    bool missing_xll() const noexcept { return waiting_for_xll() && !delivered_xll_; }
    void reset() noexcept;

private:
    Output output_;
    ExssSelection selection_;
    ExssStatics statics_;
    CoreSpan span_;
    CoreGroup group_;
    unsigned core_aus_{};
    bool priming_span_{};
    DtsDrc drc_{};
    std::optional<unsigned> es_downmix_index_;
    CoreSubbands subbands_;
    std::vector<CoreSynthesis> filters_;
    std::vector<CoreSynthesis96> filters96_;
    CoreLfe lfe_;
    HdLayout extension_layout_;
    XllBedDecoder bed_;
    HdUnfold unfold_;
    unsigned rate_{}, mode_{}, lff_{};
    unsigned hra_components_{}, hra_blocks_{};
    CoreExtension extension_{};
    bool failed_{}, delivered_xll_{};
};

} // namespace ooa::dts
