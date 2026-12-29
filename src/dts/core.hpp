// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "core_lfe.hpp"
#include "core_group.hpp"
#include "core_synthesis.hpp"
#include "xll_bed.hpp"

namespace ooa::dts {

// Serial decoder for one continuous programme. A change in Core channel
// arrangement or sample clock requires a reset, including during preroll.
class CoreDecoder {
public:
    enum class Output { core, xll, auto_heights, fixed_heights, objects, x96, es, hra,
                        mono_a, mono_b, matrix_input, xll_loro };
    explicit CoreDecoder(Output output = Output::core, core::JointCoding coding = core::JointCoding::automatic,
                         std::optional<unsigned> programme = {}, std::optional<DtsPresentation> presentation = {})
        : output_(output), presentation_(presentation), selection_{programme}, subbands_(coding),
          bed_({}, xll_output(output)) {}
    const ExssSelection& selection() const noexcept { return selection_; }
    unsigned pending_core_aus(bool include_preroll = true) const noexcept {
        return span_.count() + group_.pending(include_preroll);
    }
    bool needs_complete_preroll() const noexcept { return span_.pending(); }
    unsigned exss_core_aus() const noexcept { return core_aus_ + group_.delivered(); }
    unsigned grouped_fallback_aus() const noexcept { return group_.fallbacks(); }
    bool mixed_profiles() const noexcept { return group_.mixed_profiles(); }
    const DtsDrc& drc() const noexcept { return drc_; }
    std::optional<unsigned> es_downmix_index() const noexcept { return es_downmix_index_; }
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> access_unit, bool preroll = false);
    [[nodiscard]] DtsPcmResult decode_selected(DtsAccessUnitResult& unit, std::span<const std::uint8_t> au,
                                               bool preroll);
    // Advance a continuously transmitted, inactive mix asset without
    // contributing to the current presentation's delivery window.
    bool prime_asset(DtsAccessUnitResult& unit, std::span<const std::uint8_t> au, bool fresh);
    [[nodiscard]] DtsPcmResult decode_asset(DtsAccessUnitResult& unit, std::span<const std::uint8_t> au, bool preroll,
                                            CoreGroup* group = nullptr);
    bool fixed_heights() const noexcept {
        return (output_ == Output::auto_heights || output_ == Output::fixed_heights) && bed_.has_reference();
    }
    bool waiting_for_xll() const noexcept { return bed_.waiting(); }
    const HdLayout& xll_layout() const noexcept { return bed_.layout(); }
    bool missing_xll() const noexcept { return waiting_for_xll() && !delivered_xll_; }
    void reset() noexcept;

private:
    static constexpr XllBedDecoder::Output xll_output(Output output) noexcept {
        using Bed = XllBedDecoder::Output;
        switch (output) {
        case Output::xll_loro: return Bed::loro;
        case Output::objects: return Bed::objects;
        case Output::fixed_heights: return Bed::fixed_heights;
        case Output::auto_heights: return Bed::auto_heights;
        default: return Bed::bed;
        }
    }
    bool xll_channels() const noexcept { return output_ == Output::xll || output_ == Output::xll_loro; }
    bool uses_xll() const noexcept {
        return xll_channels() || output_ == Output::objects ||
               output_ == Output::fixed_heights || output_ == Output::auto_heights;
    }

    Output output_;
    std::optional<DtsPresentation> presentation_; // Original host selectors retain their XLL profile IDs.
    ExssSelection selection_;
    CoreSpan span_;
    CoreGroup group_;
    unsigned core_aus_{};
    bool priming_span_{};
    DtsDrc drc_{};
    std::optional<unsigned> es_downmix_index_;
    CoreSubbands subbands_;
    std::vector<CoreSynthesis> filters_;
    // Only pairs whose speaker history differs from the XLL predictor.
    std::vector<CoreSynthesis> compatible_front_, compatible_surround_;
    std::vector<CoreSynthesis96> filters96_;
    CoreLfe lfe_;
    HdLayout extension_layout_;
    XllBedDecoder bed_;
    unsigned rate_{}, arrangement_{}, lff_{};
    unsigned hra_components_{}, hra_blocks_{};
    CoreExtension extension_{};
    bool failed_{}, delivered_xll_{};
};

} // namespace ooa::dts
