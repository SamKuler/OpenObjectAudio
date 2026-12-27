// SPDX-License-Identifier: Apache-2.0
#include "xll.hpp"
#include "xll_synthesis.hpp"
#include "crc.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <utility>

namespace ooa::dts::xll {
namespace {
std::int32_t signed_code(unsigned value) {
    const auto magnitude = static_cast<std::int32_t>(value >> 1);
    return (value & 1) ? -magnitude - 1 : magnitude;
}

std::int32_t checked(std::int64_t sample) {
    if (!std::in_range<std::int32_t>(sample))
        throw std::string_view("dts_xll_overflow");
    return static_cast<std::int32_t>(sample);
}

// TS 102 114 V1.6.1 §8.5.4, pp. 145–146. The midpoint tanh formula
// reproduces all 127 positive Q16 entries of the reflection table.
void read_coefficients(Fields& fields, Predictor& predictor) {
    auto& coefficients = predictor.coefficients;
    for (unsigned i = 0; i < predictor.adaptive; ++i) {
        const auto index = signed_code(fields.read(8));
        if (index == -128) throw std::string_view("invalid_dts_xll_reflection");
        const auto magnitude = index == 0 ? 0 : static_cast<std::int32_t>(
            std::lround(65536 * std::tanh((std::abs(index) + 0.5) / 32)));
        const auto reflection = index < 0 ? -magnitude : magnitude;
        const auto previous = coefficients;
        for (unsigned j = 0; j < i; ++j) {
            const auto product = std::int64_t{reflection} * previous[i - 1 - j];
            coefficients[j] = static_cast<std::int32_t>(previous[j] + ((product + 32768) >> 16));
        }
        coefficients[i] = reflection;
    }
}

struct Coding {
    bool rice{};
    unsigned isolated{}, initial{}, initial_samples{}, residual{};

    unsigned allocation(Fields& fields, unsigned width) const {
        const auto code = fields.read(width);
        return !rice && code ? code + 1 : code;
    }

    std::int32_t sample(Fields& fields, unsigned width) const {
        if (!rice) return signed_code(fields.read(width));
        unsigned quotient{};
        while (!fields.read(1)) {
            if (quotient == (std::numeric_limits<unsigned>::max() >> width))
                throw std::string_view("dts_xll_rice_overflow");
            ++quotient;
        }
        return signed_code((quotient << width) | fields.read(width));
    }
};

// §§8.5.2.2–3. Reuse retains both entropy partitions, including the
// length of the first. Prediction itself runs continuously across segments.
struct Segment {
    bool common{};
    std::array<Coding, 16> coding{};

    void decode(Bytes data, ChannelSet& set, bool upper, unsigned start, unsigned count) {
        const Band& band = upper ? set.upper : set;
        Fields fields{BitReader(data)};
        if (!start || !fields.read(1)) {
            common = fields.read(1) != 0;
            auto active = std::span(coding).first(common ? 1 : set.channels);
            for (auto& code : active) {
                code.rice = fields.read(1) != 0;
                code.isolated = !common && code.rice && fields.read(1)
                    ? fields.read(set.allocation_bits) + 1 : 0;
            }
            for (unsigned i = 0; i < active.size(); ++i) {
                auto& code = active[i];
                code.initial_samples = 0;
                if (!start) {
                    code.initial = code.allocation(fields, set.allocation_bits);
                    code.initial_samples = common ? band.max_order : band.predictors[i].adaptive;
                }
                code.residual = code.allocation(fields, set.allocation_bits);
            }
        }
        for (unsigned ch = 0; ch < set.channels; ++ch) {
            const auto& code = coding[common ? 0 : ch];
            auto samples = band.pcm[band.order[ch]].subspan(start, count);
            for (auto& sample : samples.first(code.initial_samples))
                sample = code.sample(fields, code.initial);
            samples = samples.subspan(code.initial_samples);
            if (!code.isolated) {
                for (auto& sample : samples) sample = code.sample(fields, code.residual);
                continue;
            }
            std::array<bool, 512> isolated{};
            const auto width = static_cast<unsigned>(std::bit_width(count - 1));
            const auto locations = fields.read(width);
            for (unsigned i = 0; i < locations; ++i) {
                const auto position = fields.read(width);
                if (position >= samples.size() || isolated[position])
                    throw std::string_view("invalid_dts_xll_location");
                isolated[position] = true;
            }
            for (unsigned i = 0; i < samples.size(); ++i)
                samples[i] = isolated[i] ? signed_code(fields.read(code.isolated))
                                         : code.sample(fields, code.residual);
        }
        // §8.5.2.4. The filter history is in original channel order,
        // outside the entropy-coded residuals and pairwise decorrelation.
        if (upper && !start) {
            if (fields.read(5) != 31) throw std::string_view("invalid_dts_xll_history_width");
            for (auto& row : std::span(set.history).first(set.channels))
                for (auto& value : row)
                    value = std::bit_cast<std::int32_t>(fields.read(32));
        }
        fields.finish("invalid_dts_xll_segment_padding");
    }
};

// §§8.5.3–5. Predictor history spans segments within this frame. At order
// ≤15 the Q16 coefficient one-norm is bounded by 2^31, so the dot product
// with signed 32-bit residuals fits in a signed 64-bit accumulator.
void reconstruct(const Predictor& predictor, std::span<std::int32_t> samples) {
    for (unsigned pass = 0; pass < predictor.fixed; ++pass)
        for (unsigned i = 1; i < samples.size(); ++i)
            samples[i] = checked(std::int64_t{samples[i]} + samples[i - 1]);
    if (!predictor.adaptive) return;
    for (unsigned i = predictor.adaptive; i < samples.size(); ++i) {
        std::int64_t dot{};
        for (unsigned k = 0; k < predictor.adaptive; ++k)
            dot += std::int64_t{samples[i - 1 - k]} * predictor.coefficients[k];
        const auto prediction = std::clamp<std::int64_t>((dot + 32768) >> 16, -8388608, 8388607);
        samples[i] = checked(samples[i] - prediction);
    }
}

// §8.5.5. Use the coded order for pairs. Each plane is already stored
// at its original channel index, including any unpaired final channel.
void restore(const Band& band, unsigned channels) {
    for (unsigned ch = 0; ch < channels; ++ch) {
        auto samples = band.pcm[band.order[ch]];
        reconstruct(band.predictors[ch], samples);
        if (ch % 2) {
            const auto base = band.pcm[band.order[ch - 1]];
            const auto gain = band.pair_gain[ch / 2];
            for (unsigned i = 0; i < base.size(); ++i)
                samples[i] = checked(samples[i] + ((std::int64_t{gain} * base[i] + 4) >> 3));
        }
    }
}

// §§8.5.2.5, 8.6.1. Prediction and pairwise decorrelation use only
// high words. Low codes are unsigned and packed in original order.
void assemble(Bytes low, const Band& band, unsigned channels, unsigned start, unsigned count) {
    Fields fields{BitReader(low)};
    for (unsigned ch = 0; ch < channels; ++ch) {
        const auto [width, discarded, shift] = band.split[ch];
        if (!shift) continue;
        auto samples = band.pcm[ch].subspan(start, count);
        for (auto& sample : samples) {
            const auto high = std::int64_t{sample} * (std::int64_t{1} << shift);
            sample = checked(high + (std::int64_t{fields.read(width)} << discarded));
        }
    }
    fields.finish("invalid_dts_xll_lsb_padding");
}

// Table 8-4. Predictors, decorrelation and channel permutation are
// independent for each band. The high band signals its own precision.
void read_band(Fields& fields, const DtsXllFrame& frame, ChannelSet& set, bool upper) {
    Band& band = upper ? set.upper : set;
    const bool reorder = fields.read(1);
    const auto order_bits = static_cast<unsigned>(std::bit_width(set.channels - 1));
    unsigned seen{};
    for (unsigned ch = 0; ch < set.channels; ++ch) {
        const auto original = reorder ? fields.read(order_bits) : ch;
        if (original >= set.channels || (seen & (1U << original)))
            throw std::string_view("invalid_dts_xll_order");
        seen |= 1U << original;
        band.order[ch] = original;
    }
    if (reorder)
        for (auto& gain : std::span(band.pair_gain).first(set.channels / 2))
            if (fields.read(1)) gain = signed_code(fields.read(7));
    auto predictors = std::span(band.predictors).first(set.channels);
    for (auto& p : predictors) {
        p.adaptive = fields.read(4);
        band.max_order = std::max(band.max_order, p.adaptive);
    }
    if (band.max_order > frame.samples_per_segment)
        throw std::string_view("invalid_dts_xll_predictor");
    for (auto& p : predictors)
        if (!p.adaptive) p.fixed = fields.read(2);
    for (auto& p : predictors) read_coefficients(fields, p);

    if (upper && set.map.embedded) set.upper_downmix = fields.read(1);
    const bool split = upper ? fields.read(1) != 0 : frame.scalable_lsb;
    if (split && !frame.scalable_lsb) throw std::string_view("invalid_dts_xll_upper_split");
    auto channels = std::span(band.split).first(set.channels);
    if (split) {
        band.lsb_bytes = fields.read(frame.segment_size_bits);
        unsigned total_width{};
        for (auto& part : channels) {
            part.width = fields.read(4);
            total_width += part.width;
        }
        if (band.lsb_bytes != (total_width * frame.samples_per_segment + 7) / 8)
            throw std::string_view("invalid_dts_xll_lsb_size");
    }
    const bool adjusted = upper ? fields.read(1) != 0 : frame.scalable_lsb;
    for (auto& part : channels) {
        if (adjusted) part.discarded = fields.read(4);
        // §8.6.1: a dithered residual includes one extra bit.
        part.shift = part.width + part.discarded - (part.width && part.discarded);
        if (part.shift >= set.bits || (split && frame.fixed_lsb_width && part.shift != frame.fixed_lsb_width))
            throw std::string_view("invalid_dts_xll_lsb_width");
    }
}

Bytes verify(Bytes part, std::string_view error) {
    if (part.size() <= 2 || !valid_crc(part)) throw error;
    return part.first(part.size() - 2);
}

// Table 8-4. Subheader lengths locate later sets independently of the
// current matrix. Count the remaining primary inputs and reserve explicit
// speaker positions whose offset does not depend on another matrix.
// The normal pass verifies all CRCs and mappings.
bool following_sets(Bytes data, unsigned sets, MatrixColumns* primaries, unsigned mask_bits, unsigned& occupied) {
    for (unsigned i = 0; i < sets; ++i) {
        BitReader prefix(data);
        std::uint64_t size, count, replacement, active{1}, primary;
        if (!prefix.read(10, size)) return false;
        ++size;
        if (size < 7 || size > data.size() || !prefix.limit((size - 2) * 8 - 10)) return false;
        if (!prefix.read(4, count)) return false;
        ++count;
        if (!prefix.skip(count + 5 + 5 + 4 + 2) || !prefix.read(2, replacement) ||
            (replacement && !prefix.read(1, active)) || !prefix.read(1, primary)) return false;
        data = data.subspan(size);
        if (primary && primaries) primaries->add(static_cast<unsigned>(count), active != 0);
        if (!active) continue;
        std::uint64_t coefficients, enabled, mask;
        if (!prefix.read(1, coefficients)) return false;
        if (coefficients) continue;
        if (!prefix.skip(1) || !prefix.read(1, enabled)) return false; // bHierChSet, mask flag.
        if (!enabled) continue;
        if (!prefix.read(mask_bits, mask)) return false;
        occupied |= static_cast<unsigned>(mask);
    }
    return true;
}

// Table 8-4. A direct map needs one distinct position per channel.
bool direct_mask(std::uint64_t mask, unsigned channels, unsigned occupied) {
    return !(mask & occupied) && static_cast<unsigned>(std::popcount(mask)) == channels;
}

// §8.3.2 counts the channels of the physical target sets. Accept that
// width only when no shorter matrix, down to the selected count, can
// lead to a one-to-one map. Table 8-4 puts at least the base band
// after the coordinates. Its shortest form has one decorrelation flag,
// four adaptive and two fixed order bits per channel. A nonzero order
// needs at least one eight-bit coefficient instead of the fixed order.
bool read_matrix(BitReader& bits, const MatrixColumns& columns, unsigned channels,
                 unsigned outputs, const DtsXllFrame& frame, unsigned occupied) {
    const auto stride = outputs ? outputs : channels + 1;
    const auto selected = columns.count - columns.inactive.count();
    const auto split = frame.scalable_lsb ? frame.segment_size_bits + 8 * channels : 0;
    const auto polar_bits = 25 * channels + 1 + 6 * channels + split;
    for (unsigned i = 0; i < columns.count * stride; ++i) {
        if (i >= selected * stride && i % stride == 0) {
            auto shorter = bits;
            std::uint64_t enabled, mask;
            if (!shorter.read(1, enabled)) return false;
            if (enabled) {
                if (!shorter.read(frame.mask_bits, mask) || direct_mask(mask, channels, occupied)) return false;
            } else if (shorter.remaining_bits() >= polar_bits) return false;
        }
        // C.9 applies to every transmitted field, including gains for
        // unselected versions. Only supplementary columns have scales.
        const bool scale = !outputs && i % stride == 0;
        std::uint64_t code;
        if (!bits.read(9, code)) return false;
        const auto level = code & 255;
        if (level > 241 || (scale && level < 41)) return false;
    }
    return true;
}
} // namespace

// TS 102 114 Tables 8-4 and 8-8. Primary coefficients describe an optional
// reduced output. Supplementary rows include one scale per target channel.
std::optional<Mapping> read_mapping(BitReader& bits, unsigned channels, const MappingPrefix& previous,
                                    const DtsXllFrame& frame, Bytes following) {
    constexpr unsigned outputs[]{1, 2, 2, 3, 3, 4, 4};
    std::uint64_t primary, coefficients, embedded{}, type{}, hierarchy, enabled, mask;
    if (!bits.read(1, primary) || !bits.read(1, coefficients)) return {};
    if (coefficients && (!bits.read(1, embedded) ||
        (primary && (!bits.read(3, type) || type >= std::size(outputs))))) return {};
    if (!bits.read(1, hierarchy)) return {};
    const bool supplementary = previous.total != previous.primary;
    const bool active = !(frame.inactive_sets & (1u << previous.wire_sets));
    if (primary) {
        // Even an inactive parallel matrix must already have seen all
        // its targets. An independent inactive set imposes no such bound.
        if (supplementary || previous.parallel_matrix) return {};
        // §8.3.2 describes a reduction of the whole primary group.
        // Its sole owner can be a fixed set or the selected version.
        if (coefficients && (!active || previous.primary_matrix)) return {};
    } else if (!previous.primary || (embedded && previous.embedded_hierarchy &&
                                     *previous.embedded_hierarchy != (hierarchy != 0))) {
        return {};
    }
    Mapping result{.primary = primary != 0, .hierarchical = hierarchy != 0, .embedded = embedded != 0,
                   .loro = type == 1, .first = previous.total, .matrix = {}};
    auto occupied = active ? previous.speakers : 0u;
    if (coefficients) {
        auto columns = hierarchy && !primary ? previous.hierarchy_columns : previous.primary_columns;
        if (primary) {
            // §8.3.2, p. 130. N covers the whole primary group regardless
            // of which set carries the reduction matrix.
            columns.add(channels, active);
        } else {
            // §8.6.2.3–4. Parallel rows reach all primaries. A hierarchy
            // reaches its earlier members and must lead to a primary set.
            const auto primaries = (std::uint64_t{1} << previous.primary) - 1;
            result.target_mask = hierarchy ? previous.hierarchy_mask : primaries;
            if (!(result.target_mask & primaries)) return {};
        }
        if ((primary || (active && columns.inactive.any())) &&
            !following_sets(following, frame.channel_sets - previous.wire_sets - 1,
                            primary ? &columns : nullptr, frame.mask_bits, occupied)) return {};
        result.matrix = Matrix{Fields{bits}, columns};
        if (!read_matrix(bits, columns, channels, primary ? outputs[type] : 0, frame, occupied)) return {};
    }
    if (!bits.read(1, enabled) || !enabled || !bits.read(frame.mask_bits, mask) ||
        !direct_mask(mask, channels, occupied)) return {};
    result.speakers = static_cast<unsigned>(mask);
    return result;
}

std::optional<DtsXllFrame> read_uhd_header(Bytes data, bool exact, std::size_t* required) {
    const auto incomplete = [&](unsigned size) {
        if (required) *required = size;
        return std::nullopt;
    };
    if (data.size() < 4) return incomplete(4);
    Fields prefix{BitReader(data)};
    if (prefix.read(32) != 0x41a29547) throw std::string_view("invalid_dts_uhd_xll_sync");
    if (data.size() < 6) return incomplete(6);
    prefix.read(4);
    const auto size = prefix.read(8) + 1;
    if (size < 7 || (exact && data.size() != size))
        throw std::string_view("invalid_dts_uhd_xll_header_size");
    if (data.size() < size) return incomplete(size);
    if (!valid_crc(data.subspan(4, size - 4))) throw std::string_view("dts_uhd_xll_header_crc");
    Fields header{BitReader(data.subspan(4, size - 6))};
    DtsXllFrame frame;
    read_common(header, frame);
    if (frame.version != 1) throw std::string_view("unsupported_dts_uhd_xll_frame");
    if (frame.byte_count <= size) throw std::string_view("invalid_dts_uhd_xll_extent");
    if (required) *required = size;
    return frame;
}

// TS 102 114 Table 8-4. The size includes the 10-bit length and the CRC.
unsigned set_header_size(Bytes data) {
    Fields prefix{BitReader(data)};
    const auto bytes = prefix.read(10) + 1;
    if (bytes < 4) throw std::string_view("invalid_dts_xll_set_size");
    return bytes;
}

SetHeader read_set_header(Bytes& data, bool allow_residuals) {
    const auto bytes = set_header_size(data);
    if (bytes > data.size()) throw std::string_view("invalid_dts_xll_set_size");
    const auto header = data.first(bytes);
    if (!valid_crc(header)) throw std::string_view("dts_xll_set_crc");
    data = data.subspan(bytes);
    SetHeader set{{BitReader(header.first(bytes - 2))}};
    auto& fields = set.fields;
    fields.read(10);
    set.channels = fields.read(4) + 1;
    set.residual_mask = fields.read(set.channels) ^ ((1U << set.channels) - 1);
    if (set.residual_mask && !allow_residuals)
        throw std::string_view("unsupported_dts_xll_residuals");
    set.bits = fields.read(5) + 1;
    set.storage_bits = fields.read(5) + 1;
    set.rate = dts_hd_sample_rates[fields.read(4)];
    return set;
}

ChannelSet read_set(Bytes& data, const DtsXllFrame& frame, unsigned sample_rate, Carrier carrier,
                    const MappingPrefix& previous) {
    auto header = read_set_header(data, carrier == Carrier::bed);
    auto& fields = header.fields;
    ChannelSet set;
    set.channels = header.channels;
    set.residual_mask = header.residual_mask;
    set.bits = header.bits;
    set.storage_bits = header.storage_bits;
    // Tables 8-4/8-5 distinguish the source precision from the storage
    // width used for ABIT. ExSS feeds may pack the source word directly.
    const bool exss = carrier == Carrier::bed || carrier == Carrier::matrix;
    if (set.bits < 16 || set.bits > set.storage_bits || set.storage_bits > 24 ||
        (!exss && set.storage_bits != 16 && set.storage_bits != 24) ||
        header.rate != sample_rate || sample_rate > 192000 || fields.read(2))
        throw std::string_view("unsupported_dts_xll_set");
    set.replacement = fields.read(2);
    if (set.replacement) {
        if (carrier != Carrier::bed && carrier != Carrier::matrix)
            throw std::string_view("unsupported_dts_xll_replacement");
        fields.read(1); // Activity is already recorded in frame.inactive_sets.
    }
    if (carrier == Carrier::bed) {
        const auto mapping = read_mapping(fields.bits, set.channels, previous, frame, data);
        if (!mapping) throw std::string_view("unsupported_dts_xll_bed_mapping");
        set.map = *mapping;
    } else if (fields.read(carrier == Carrier::hd_objects ? 2 : 1)) {
        throw std::string_view("unsupported_dts_xll_set");
    }
    set.bands = read_band_count(fields.bits, sample_rate);
    if (!set.bands) throw std::string_view("truncated_dts_xll_data");
    if (set.bands > 2) throw std::string_view("unsupported_dts_xll_bands");
    // TS 102 114 Table 8-4 uses a four-bit ABIT for a single set in
    // 16-bit storage. The ExSS two-band bed profile uses a wider field.
    const bool wide = set.storage_bits > 16 || frame.channel_sets > 1 ||
                      (carrier == Carrier::bed && set.bands == 2);
    set.allocation_bits = wide ? 5 : 4;
    read_band(fields, frame, set, false);
    if (set.bands == 2) read_band(fields, frame, set, true);
    // Table 8-4 permits arbitrary reserved bits before the CRC. The
    // HD extensions use only zero alignment before the checksum.
    if (carrier == Carrier::height || carrier == Carrier::hd_objects) fields.finish("invalid_dts_xll_set_padding");
    return set;
}

void ChannelSet::bind_planes(std::span<std::int32_t>& low, std::span<std::int32_t>& high, unsigned samples) {
    for (unsigned ch = 0; ch < channels; ++ch) {
        pcm[ch] = low.first(samples);
        low = low.subspan(samples);
        if (bands == 2) {
            upper.pcm[ch] = high.first(samples);
            high = high.subspan(samples);
        }
    }
}

void ChannelSet::write_pcm(unsigned channel, std::span<std::int32_t> scratch,
                           std::span<float> output, unsigned stride) const {
    std::span<const std::int32_t> signal = pcm[channel];
    if (bands == 2) {
        synthesize(signal, upper.pcm[channel], history[channel], scratch);
        signal = scratch;
    }
    // Source precision applies to the restored waveform. Neither a
    // folded bed nor the individual frequency bands have this bound.
    const auto limit = 1 << (bits - 1);
    const auto scale = 1.0f / static_cast<float>(limit);
    for (std::size_t i = 0; i < signal.size(); ++i) {
        const auto sample = signal[i];
        if (sample < -limit || sample >= limit) throw std::string_view("dts_xll_pcm_range");
        output[i * stride] = static_cast<float>(sample) * scale;
    }
}

// §8.4.2 Figure 8-4. NAVI lists all segments of the low band before
// the upper band. Each segment contains the channel sets in wire order.
Bytes decode_segments(Bytes data, const DtsXllFrame& frame, std::span<ChannelSet> sets,
                      Carrier carrier) {
    const auto bands = sets.front().bands;
    // All wire sets have NAVI entries. Only active versions own decoder
    // state and output planes. Extension layers keep their own set count.
    const unsigned inactive = carrier == Carrier::bed || carrier == Carrier::matrix ? frame.inactive_sets : 0;
    const auto coded_sets = sets.size() + std::popcount(inactive);
    const auto size = (frame.segment_size_bits * frame.segments * coded_sets * bands + 7) / 8 + 2;
    if (size > data.size()) throw std::string_view("short_dts_xll_navi");
    const auto navi = carrier != Carrier::uhd ? data.first(size) : data.last(size);
    if (!valid_crc(navi)) throw std::string_view("dts_xll_navi_crc");
    auto payload = carrier != Carrier::uhd ? data.subspan(size) : data.first(data.size() - size);
    Fields index{BitReader(navi.first(size - 2))};
    for (unsigned b = 0; b < bands; ++b) {
        const bool upper = b != 0;
        // Replay this band's part of NAVI after inverse prediction. No
        // per-segment allocation is needed to hold the low words.
        auto visit = [&](Fields& nav, Bytes& remaining, auto consume) {
            for (unsigned i = 0; i < frame.segments; ++i) {
                for (unsigned wire = 0, j = 0; wire < coded_sets; ++wire) {
                    const auto code = nav.read(frame.segment_size_bits);
                    if (code >= remaining.size()) throw std::string_view("invalid_dts_xll_segment_size");
                    const auto bytes = static_cast<std::size_t>(code) + 1;
                    auto segment = remaining.first(bytes);
                    remaining = remaining.subspan(bytes);
                    if (!(inactive & (1u << wire))) consume(i * frame.samples_per_segment, j++, segment);
                }
            }
        };
        auto low_index = index;
        auto low_payload = payload;
        std::array<Segment, max_sets> state{};
        const bool band_crc = upper && frame.band_crc == 3;
        const bool low_crc = !upper && frame.band_crc >= 2;
        auto select = [&](unsigned j) -> const Band& { return upper ? sets[j].upper : sets[j]; };
        auto tail = [&](unsigned j) {
            const auto low = select(j).lsb_bytes;
            return low + (low && low_crc ? 2u : 0u);
        };
        visit(index, payload, [&](unsigned start, unsigned j, Bytes data) {
            // Table 8-2. Only band 0 has separate MSB and LSB checksums.
            if (band_crc) data = verify(data, "dts_xll_band_crc");
            if (tail(j) >= data.size()) throw std::string_view("invalid_dts_xll_lsb_size");
            auto high = data.first(data.size() - tail(j));
            if (!upper && frame.band_crc) high = verify(high, "dts_xll_msb_crc");
            state[j].decode(high, sets[j], upper, start, frame.samples_per_segment);
        });
        for (unsigned j = 0; j < sets.size(); ++j) restore(select(j), sets[j].channels);
        if (frame.scalable_lsb || upper) {
            visit(low_index, low_payload, [&](unsigned start, unsigned j, Bytes data) {
                if (band_crc) data = data.first(data.size() - 2);
                auto low = data.last(tail(j));
                if (!low.empty() && low_crc) low = verify(low, "dts_xll_lsb_crc");
                assemble(low, select(j), sets[j].channels, start, frame.samples_per_segment);
            });
        }
    }
    index.finish("invalid_dts_xll_navi_padding");
    return payload;
}

Extension decode_extension(Bytes data, const DtsXllFrame& frame, Carrier carrier,
                           std::span<std::array<std::int32_t, 512>> pcm) {
    auto set = read_set(data, frame, 48000, carrier);
    if (set.channels != pcm.size() || set.storage_bits != 24)
        throw std::string_view(carrier == Carrier::height ? "unsupported_dts_height_set"
                                                        : "unsupported_dts_hd_object_waveforms");
    for (unsigned ch = 0; ch < set.channels; ++ch) set.pcm[ch] = pcm[ch];
    const auto trailer = decode_segments(data, frame, {&set, 1}, carrier);
    const auto limit = 1 << (set.bits - 1);
    for (auto& plane : pcm)
        for (auto& sample : plane) {
            if (sample < -limit || sample >= limit) throw std::string_view("dts_xll_pcm_range");
            sample *= 1 << (24 - set.bits);
        }
    return {trailer, set.bits};
}

} // namespace ooa::dts::xll
