// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/bit_reader.hpp>
#include <ooa/dts_hd.hpp>
#include <bitset>
#include <optional>

namespace ooa::dts::xll {

using Bytes = std::span<const std::uint8_t>;
inline constexpr unsigned max_primary = 4, max_supplementary = 2;
inline constexpr unsigned max_sets = max_primary + max_supplementary;

// The contribution starts at SYNCXLL. A partial common header has
// byte_count zero until its size and CRC are available.
DtsXllFrame inspect_buffered(Bytes data, DtsHdComponent& component, bool speaker_feeds);

struct Fields {
    BitReader bits;

    unsigned read(unsigned width) {
        std::uint64_t value;
        if (!bits.read(width, value)) throw std::string_view("truncated_dts_xll_data");
        return static_cast<unsigned>(value);
    }

    void finish(std::string_view error) {
        if (bits.remaining_bits() > 7 || read(static_cast<unsigned>(bits.remaining_bits())))
            throw error;
    }
};

// Tables 8-1 and 8-4 allow 16 physical sets of 16 channels. An
// inactive version can occupy matrix slots but has no PCM planes.
struct MatrixColumns {
    unsigned count{};
    std::bitset<16 * 16> inactive;

    void add(unsigned channels, bool active) {
        if (!active)
            for (unsigned i = 0; i < channels; ++i) inactive[count + i] = true;
        count += channels;
    }
};

struct Matrix {
    Fields fields;
    MatrixColumns columns;

    // Table 8-4, §8.6.2.1. An unselected version has coefficients
    // on the wire but no signal plane. A primary row has one code per
    // input. A supplementary target has a scale and one code per source.
    void read_selected(unsigned codes_per_column, auto consume) {
        for (unsigned i = 0; i < columns.count; ++i) {
            // read_matrix has already checked every code in this row.
            if (columns.inactive[i]) (void)fields.bits.skip(9 * codes_per_column);
            else consume(fields);
        }
    }
};

// The direct mapping is inspected before ExSS inheritance is available.
// A decoder can revisit the matrix while the AU is alive. Its presence
// is distinct from the encoder having already folded a channel set.
struct Mapping {
    bool primary{}, hierarchical{}, embedded{}, loro{};
    unsigned speakers{}, first{};
    std::uint64_t target_mask{}; // One bit per destination plane, in active set order.
    std::optional<Matrix> matrix;
};

// §8.3.2. Only bHierChSet members contribute columns to a hierarchical
// matrix. Other selected sets still occupy their own decoded planes.
struct MappingPrefix {
    unsigned total{}, primary{}, primary_sets{}, wire_sets{}, speakers{};
    MatrixColumns primary_columns{}, hierarchy_columns{};
    std::uint64_t hierarchy_mask{};
    bool primary_matrix{}, parallel_matrix{};
    // Only supplementary sets folded by the encoder establish the
    // reversal order. An independent replacement has no such fold.
    std::optional<bool> embedded_hierarchy;

    void add(const Mapping& map, unsigned channels, bool active) {
        // Matrix widths depend on the transmitted headers. Only
        // selected versions occupy decoded planes.
        ++wire_sets;
        if (map.primary) primary_columns.add(channels, active);
        if (map.hierarchical) hierarchy_columns.add(channels, active);
        if (map.matrix) {
            if (map.primary) primary_matrix = true;
            else if (!map.hierarchical) parallel_matrix = true;
        }
        if (!active) return;
        // The direct speaker mask permits at most 32 distinct active feeds.
        speakers |= map.speakers;
        if (map.hierarchical) hierarchy_mask |= ((std::uint64_t{1} << channels) - 1) << total;
        total += channels;
        if (map.primary) {
            ++primary_sets;
            primary += channels;
        } else if (map.embedded) embedded_hierarchy = map.hierarchical;
    }
};
std::optional<Mapping> read_mapping(BitReader& bits, unsigned channels, const MappingPrefix& previous,
                                    const DtsXllFrame& frame, Bytes following);

// Table 8-4. The extra frequency band bit follows the channel mapping.
inline unsigned read_band_count(BitReader& bits, unsigned rate) {
    if (rate <= 96000) return 1;
    std::uint64_t extra;
    if (!bits.read(1, extra)) return 0;
    return extra ? 4 : 2;
}

// TS 102 114 Table 8-1. The carriers bound the reader to the
// CRC-protected fields between SYNCXLL and the checksum.
inline void read_common(auto& header, DtsXllFrame& xll) {
    xll.version = header.read(4) + 1;
    if (xll.version != 1) return;
    header.read(8); // Header size, already used to locate the CRC.
    xll.byte_count = std::uint64_t{header.read(header.read(5) + 1)} + 1;
    xll.channel_sets = header.read(4) + 1;
    xll.segments = 1U << header.read(4);
    xll.samples_per_segment = 1U << header.read(4);
    xll.segment_size_bits = header.read(5) + 1;
    xll.band_crc = header.read(2);
    xll.scalable_lsb = header.read(1);
    xll.mask_bits = header.read(5) + 1;
    if (xll.scalable_lsb) xll.fixed_lsb_width = header.read(4);
}

// TS 103 491 Table 4-2. One 0x40 common header. With a prefix of a
// smoothed payload, report the next useful byte count on incomplete input.
inline constexpr unsigned max_uhd_header = 1u << 8; // Header size minus one.
std::optional<DtsXllFrame> read_uhd_header(Bytes data, bool exact, std::size_t* required = nullptr);

// Table 8-4. The protected prefix includes the encoded sample rate.
// Leave the bit cursor on nFsInterpolate for the waveform decoder.
struct SetHeader {
    Fields fields;
    unsigned channels{}, residual_mask{}, bits{}, storage_bits{}, rate{};
};
unsigned set_header_size(Bytes prefix);
SetHeader read_set_header(Bytes& data, bool allow_residuals);

struct Predictor {
    unsigned adaptive{}, fixed{};
    std::array<std::int32_t, 15> coefficients{};
};

struct Split {
    unsigned width{}, discarded{}, shift{};
};

struct Band {
    unsigned max_order{};
    unsigned lsb_bytes{}; // Per segment, excluding any CRC.
    std::array<Split, 16> split{}; // Original channel order after pairwise reconstruction.
    std::array<unsigned, 16> order{};
    std::array<std::int32_t, 8> pair_gain{};
    std::array<Predictor, 16> predictors{};
    std::array<std::span<std::int32_t>, 16> pcm{}; // Signed source precision, one frame per original channel.
};

// The base band is present in every carrier. Dual-band sets add a
// separately predicted upper band and a per-channel synthesis history.
struct ChannelSet : Band {
    unsigned channels{}, bits{}, storage_bits{}, allocation_bits{};
    unsigned replacement{}; // Table 8-7, zero for a fixed channel set.
    Mapping map{}; // Direct speaker feeds in the main XLL stream.
    unsigned residual_mask{}; // Original set order. Each set bit needs the corresponding Core signal.
    unsigned bands{1};
    Band upper{};
    bool upper_downmix{};
    std::array<std::array<std::int32_t, 7>, 16> history{};

    // Bind consecutive planes in the caller's band-major storage.
    void bind_planes(std::span<std::int32_t>& low, std::span<std::int32_t>& high, unsigned samples);
    // After any embedded mix and residuals have been undone. Dual-band
    // channels share one full-rate scratch plane, consumed in turn.
    void write_pcm(unsigned channel, std::span<std::int32_t> scratch,
                   std::span<float> output, unsigned stride) const;
};

// Main beds use direct speaker masks. Other carriers have their own bindings.
enum class Carrier { height, uhd, hd_objects, bed, matrix };
ChannelSet read_set(Bytes& data, const DtsXllFrame& frame, unsigned sample_rate, Carrier carrier,
                    const MappingPrefix& previous = {});

// One set per HD extension layer, up to max_sets per bed and two per UHD audio chunk.
// The return value is any remaining payload after the final coded segment.
Bytes decode_segments(Bytes data, const DtsXllFrame& frame, std::span<ChannelSet> sets,
                      Carrier carrier);

// One 48 kHz XLL extension set per layer. Its inverse fold consumes
// signed 24-bit samples, regardless of the set's own split and precision.
struct Extension {
    Bytes trailer;
    unsigned bits;
};
Extension decode_extension(Bytes data, const DtsXllFrame& frame, Carrier carrier,
                           std::span<std::array<std::int32_t, 512>> pcm);

} // namespace ooa::dts::xll
