// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "core.hpp"
#ifdef OOA_HAVE_DTS_LBR
#include "lbr.hpp"
#endif
#include <variant>

namespace ooa::dts {

// The single-programme reader and each voice in a mix resolve the same
// component declarations after the ExSS directory has selected an asset.
namespace channel {
enum class Source { core, matrix_input, matrix_xll, es, x96, hra, ma, xll, express };
constexpr bool requires_matrix(Source source) {
    return source == Source::matrix_input || source == Source::matrix_xll;
}
using Decoder = std::variant<CoreDecoder, XllBedDecoder
#ifdef OOA_HAVE_DTS_LBR
                             , LbrDecoder
#endif
                             >;
Source source(const DtsAccessUnitResult& unit);
Decoder make_decoder(Source kind, core::JointCoding coding = core::JointCoding::automatic);
} // namespace channel

class NativeAutoDecoder {
public:
    // Native auto reports the decoded channel profile. An explicit
    // presentation retains the original selectors' carrier profile IDs.
    explicit NativeAutoDecoder(std::optional<unsigned> programme = {},
                               std::optional<DtsPresentation> presentation = {})
        : selection_{programme}, presentation_(presentation) {}
    [[nodiscard]] DtsPcmResult decode(std::span<const std::uint8_t> packet, bool preroll = false);
    const ExssSelection& selection() const noexcept { return selection_; }
    const char* backend_profile() const noexcept;
    const CoreDecoder* core() const noexcept { return decoder_ ? std::get_if<CoreDecoder>(&*decoder_) : nullptr; }
    const XllBedDecoder* standalone() const noexcept {
        return decoder_ ? std::get_if<XllBedDecoder>(&*decoder_) : nullptr;
    }
    unsigned pending_core_aus(bool include_preroll = true) const noexcept {
        return core() ? core()->pending_core_aus(include_preroll) : 0;
    }
    unsigned exss_core_aus() const noexcept { return core() ? core()->exss_core_aus() : 0; }
    unsigned grouped_fallback_aus() const noexcept { return core() ? core()->grouped_fallback_aus() : 0; }
    bool mixed_profiles() const noexcept { return core() && core()->mixed_profiles(); }
    bool missing_xll() const noexcept {
        return core() ? core()->missing_xll() : standalone() && standalone()->missing_xll();
    }
    bool muted() const noexcept { return standalone() && standalone()->muted(); }
    bool fade_in() const noexcept { return standalone() && standalone()->fade_in(); }
    void reset() noexcept {
        decoder_.reset();
        selection_ = {selection_.presentation};
    }

private:
    ExssSelection selection_;
    std::optional<DtsPresentation> presentation_;
    channel::Source source_{};
    std::optional<channel::Decoder> decoder_;
};

} // namespace ooa::dts
