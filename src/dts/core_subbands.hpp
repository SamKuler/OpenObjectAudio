// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "speaker_masks.hpp"
#ifdef OOA_HAVE_DTS_HRA
#include "core_xxch.hpp"
#endif

#include <ooa/bit_reader.hpp>
#include <ooa/dts_hd.hpp>
#include <ooa/dts_probe.hpp>
#include <ooa/speaker_layout.hpp>

#include <algorithm>
#include <array>
#include <iterator>
#include <optional>
#include <random>
#include <string_view>
#include <vector>

namespace ooa::dts {

namespace core {
enum class JointCoding { automatic, local, dca };

struct JointSource {
    unsigned channel{}, end{}; // One-based transmitted channel, exclusive coded band limit.
};

// TS 102 114 Tables 6-9 and 6-24 index within the set. In the DCA
// convention the preceding full-band channel occupies index 1 instead.
// Only directly coded bands can supply a joint signal.
inline JointSource set_source(JointCoding coding, unsigned code, unsigned end,
                              JointSource previous, auto in_set) {
    const auto local = in_set(code);
    if (coding == JointCoding::local || !previous.channel) return local;
    const auto dca = code == 1 ? previous : in_set(code - 1);
    if (coding == JointCoding::dca) return dca;
    if (dca.end <= end) return local;
    // Crossing the set boundary requires explicit DCA mode. Within
    // the set either convention can identify the only available band.
    if (code == 1 || local.end > end) throw std::string_view("unsupported_dts_joint_source");
    return dca;
}
} // namespace core

using CoreBlock = std::array<std::int32_t, 32>;

using CoreBlock96 = std::array<std::int32_t, 64>;

enum class CoreExtension { none, x96, xch, xxch };

struct CoreExtensions {
    std::span<const std::uint8_t> x96{}, xxch{}, xbr{};
};

struct CoreBands {
#ifdef OOA_HAVE_DTS_HRA
    std::vector<XxchMix> xxch;
#endif
    bool perfect{}, sum_front{}, sum_surround{}, es{};
    DtsDrc drc{}; // One code per 256 Core samples, including replicated subframe RANGE.
    std::optional<unsigned> es_downmix_index;
    std::array<SpeakerRole, std::size(hd_speakers)> order{};
    std::span<const SpeakerRole> roles() const { return std::span(order).first(channels.size()); }
    // Core followed by XXCH in speaker mask order, then by 32-sample block and band.
    std::vector<std::vector<CoreBlock>> channels;
    // Combined Core and X96 samples, before the sum/difference matrix.
    // One 64-band block for each Core block, only on explicit X96 decode.
    std::vector<std::vector<CoreBlock96>> x96;
    std::vector<std::int32_t> lfe; // Dequantized, in decimated sample order.

    // Tables 6-23 and 7-10. Extension coders follow channel-set order,
    // whereas synthesis and predictor state follow the speaker mask.
    using PlaneIndices = std::array<unsigned, std::size(hd_speakers)>;
    PlaneIndices plane_indices() const noexcept;
};

class CoreSubbands {
public:
    explicit CoreSubbands(core::JointCoding coding = core::JointCoding::automatic) : coding_(coding) {}
    core::JointCoding joint_coding() const noexcept { return coding_; }

    // Probed Core frames of a single programme, in transmission order.
    // Each external component includes its protected frame header.
    [[nodiscard]] CoreBands decode(const DtsFrame& core, CoreExtension ext = CoreExtension::none,
                                   CoreExtensions external = {});

    // One reassembled Core frame, with an optional XXCH component per ExSS interval.
    [[nodiscard]] std::vector<CoreBands> decode_windows(const DtsFrame& core, unsigned count,
        std::span<const std::span<const std::uint8_t>> xxch = {});

private:
    CoreBands decode_frame(const DtsFrame& core, CoreExtension ext, CoreExtensions external,
        std::span<CoreBands> windows, std::span<const std::span<const std::uint8_t>> xxch);
    core::JointCoding coding_;
#ifdef OOA_HAVE_DTS_HRA
    unsigned xxch_mask_{};
#endif
    std::vector<std::array<CoreBlock, 4>> history_;
    std::vector<std::array<CoreBlock96, 4>> history96_;
    std::minstd_rand noise96_;
    void decode_extension(CoreBands& output, std::span<const std::uint8_t> data, bool external,
                          std::span<const unsigned> groups, unsigned blocks, bool crc, bool sync_each);
};

namespace core {

struct Fields {
    BitReader bits;

    unsigned read(unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw std::string_view("truncated_dts_core_data");
        return static_cast<unsigned>(value);
    }

    int linear(unsigned width) {
        const auto sign = 1U << (width - 1);
        return static_cast<int>(read(width) ^ sign) - static_cast<int>(sign);
    }

    unsigned book() {
        const auto code = read(3);
        if (code == 7) throw std::string_view("invalid_dts_core_codebook");
        return code;
    }
};

inline std::int32_t clip(std::int64_t value) {
    return static_cast<std::int32_t>(std::clamp<std::int64_t>(value, -8388608, 8388607));
}

// TS 102 114 Tables 5-21, 5-26 and 5-27. The last selector of each
// width uses either a four-sample block or straight two's complement.
inline constexpr unsigned widths[]{0, 1, 2, 2, 2, 2, 3, 3, 3, 3, 3};

struct Codebook {
    unsigned selector{};
    int adjustment{}; // Q4, present only for Huffman-coded samples.
};

std::array<int, 8> read_scalar(Fields& bits, unsigned allocation, Codebook book, int scale);
#ifdef OOA_HAVE_DTS_HRA
std::array<int, 8> read_lossless(Fields& bits, unsigned allocation, int scale);
#endif
int scale_code(Fields& bits, unsigned book, int previous);

// C.3.3 and D.10.1. History contains the four most recent reconstructed
// samples of the same layer, including subframes without prediction.
template<class Block>
void predict_band(std::span<Block> blocks, const std::array<Block, 4>& history,
                  unsigned n, const std::int16_t* coefficients) {
    for (unsigned i = 0; i < blocks.size(); ++i) {
        std::int64_t dot{};
        for (unsigned k = 0; k < 4; ++k) {
            const auto previous = i > k ? blocks[i - 1 - k][n] : history[3 + i - k][n];
            dot += std::int64_t{previous} * coefficients[k];
        }
        const auto prediction = clip((dot + 4096) >> 13);
        blocks[i][n] = clip(blocks[i][n] + prediction);
    }
}

} // namespace core
} // namespace ooa::dts
