// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../dts/uhd_framer.hpp"
#include "../dts/xll_buffer.hpp"

#include <ooa/dts_hd_burst.hpp>
#include <optional>

namespace ooa::iec {

using Bytes = std::span<const std::uint8_t>;

inline unsigned word(Bytes data, std::size_t pos) {
    return data[pos] | (unsigned{data[pos + 1]} << 8);
}

struct DtsIvHeader {
    unsigned period_bytes{}, pd{}, payload_pos{}, hd_size{};
    bool uhd{}, pause{}, stop{}, flagged{}, associated{};
    bool stereo_only{}; // An associated Pa lies between eight-lane frame boundaries.

    // A complete eight-byte IEC preamble, before reserving payload space.
    std::string_view parse(Bytes preamble, unsigned pause_channels = 0, bool resync = false) noexcept;
    // hd_size remains zero until all twelve profile-0 wrapper bytes arrive.
    std::string_view read_hd_wrapper(Bytes wire) noexcept;
    // Search can begin inside another service. Bytes extend only to its last word.
    bool invalid_associated_payload(Bytes wire);
    // The first Pa predates the continuous capture and follows any delivered AU.
    bool capture_continuation(Bytes wire, unsigned stride, std::uint64_t contiguous, std::uint64_t elapsed);
    // One pause interval in bytes. The lookahead may include further
    // preambles. Nullopt requests more input, zero indicates bad framing.
    std::optional<std::size_t> pause_length(Bytes wire, bool aligned, bool at_end) const noexcept;
    bool invalid_spacing(Bytes wire, bool allow_associated);

private:
    // Pd includes alignment bytes after an HD AU. Check these as
    // padding, but start the inter-burst gap after the entire Pd.
    unsigned used_bytes() const noexcept { return hd_size ? 12 + hd_size : pd; }
    std::size_t checked_{}, payload_end_{}, next_pa_{};
};

// The file inspector also verifies the splitting policy of a single OOA
// sender. A receiver follows each sequence's own count and delay factor.
class DtsIvReader {
public:
    enum class Mode { receive, verify_sender };
    explicit DtsIvReader(Mode mode) : mode_(mode) {}

    // Supply a growing prefix starting at Pa. Only a full period commits
    // framing history and can complete an AU (pending() becomes false).
    struct Result {
        std::string_view error{};
        bool sequence_error{}; // Report the first Pa of the AU.
        bool new_segment{}; // A fresh decoder is needed at this Pa.
    };
    [[nodiscard]] Result push(DtsIvHeader& header, Bytes wire, bool resync = false);
    [[nodiscard]] std::string_view finish() const;
    bool pending() const noexcept { return next_ != 0; }
    Bytes payload() const noexcept { return au_; }
    unsigned carrier_rate{}, source_rate{}, channels{}, frames{}, bursts{1}, delay_factor{};
    bool fefe{};

private:
    Mode mode_;
    dts::UhdFramer framer_;
    DtsHdBurstPacker hd_;
    // ExSS 0 has eight logical asset IDs. Track them across physical reorderings.
    std::array<dts::XllBuffer, 8> xll_;
    unsigned xll_active_{}, xll_ready_{};
    std::string_view check_xll(DtsAccessUnitResult& parsed, bool resync);
    struct LbrStream {
        struct Asset {
            unsigned rate{}, speakers{}, flags{};
            bool operator==(const Asset&) const = default;
        };
        std::array<Asset, 8> assets{};
        std::array<unsigned, 8> presentation_masks{};
        bool pending_change{};
    } lbr_;
    bool update_lbr(const DtsAccessUnitResult& parsed);
    std::vector<std::uint8_t> au_;
    std::size_t prefix_required_{};
    dts::UhdExtent extent_;
    void unpack(DtsIvHeader& header, Bytes wire, unsigned start, unsigned end);
    unsigned next_{}, first_size_{}, previous_size_{}, period_bytes_{};
    bool stereo_only_{};
    std::string_view check_hd_interval(const DtsHdFrame& hd, Bytes exss, const DtsFrame& core,
                                       unsigned period, bool resync);
    Result read_hd(DtsIvHeader& header, Bytes wire, bool resync);
};

} // namespace ooa::iec
