// SPDX-License-Identifier: Apache-2.0
#include <ooa/truehd_decoder.hpp>
#include "truehd_dither.hpp"
#include "truehd_residual.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace ooa {
namespace {
using Sample = std::int32_t;
constexpr auto max_channels = TruehdPcmResult::max_channels;
using Row = std::array<Sample, max_channels + 2>; // Two extra source columns for 31EA dither.

struct Failure { std::string_view reason; };
struct Syntax {
    BitReader bits;
    unsigned read(unsigned width) {
        std::uint64_t n;
        if (!bits.read(width, n)) throw Failure{"truncated_block"};
        return static_cast<unsigned>(n);
    }
    int signed_field(unsigned width) {
        const auto sign = 1 << (width - 1);
        return (static_cast<int>(read(width)) ^ sign) - sign;
    }
};

enum class FilterKind { fir, iir };

template <FilterKind Kind> struct Filter {
    static constexpr bool feedback = Kind == FilterKind::iir;
    static constexpr unsigned capacity = feedback ? 4 : 8;
    unsigned order{}, shift{};
    std::array<int, capacity> coefficients{};
    std::array<Sample, capacity> history{};

    void read(Syntax& s) {
        order = s.read(4);
        if (!order) return;
        if (order > capacity) throw Failure{feedback ? "unsupported_iir_order" : "unsupported_fir_order"};
        shift = s.read(4);
        const auto width = s.read(5);
        const auto scale_bits = s.read(3);
        if (!width || width + scale_bits > 16) throw Failure{"unsupported_coefficient_width"};
        const auto scale = 1 << scale_bits;
        for (unsigned i = 0; i < order; ++i) coefficients[i] = s.signed_field(width) * scale;
        if (!s.read(1)) return;
#ifndef OOA_EXPERIMENTAL_TRUEHD_FIR_STATE
        if constexpr (!feedback) throw Failure{"unsupported_filter_state"};
#endif
        // The experimental FIR interpretation uses the IIR state syntax,
        // newest first. Its history holds signed 24-bit reconstructed samples.
        const auto state_width = s.read(4);
        const auto state_scale = 1 << s.read(4);
        for (unsigned i = 0; i < order; ++i) {
            const auto value = state_width ? s.signed_field(state_width) * state_scale : 0;
            if (!feedback && (value < -8388608 || value > 8388607)) throw Failure{"filter_state_out_of_range"};
            history[i] = value;
        }
    }

    std::int64_t dot() const {
        std::int64_t sum = 0;
        for (unsigned i = 0; i < order; ++i)
            sum += std::int64_t{history[i]} * coefficients[i];
        return sum;
    }

    void push(Sample value) {
        std::copy_backward(history.begin(), history.end() - 1, history.end());
        history[0] = value;
    }
};

struct Channel {
    Filter<FilterKind::fir> fir;
    Filter<FilterKind::iir> iir;
    int offset{};
    unsigned book{}, lsbs{24};

    Sample sample(Syntax& s, unsigned quant) {
        Sample residual;
        if (!detail::read_truehd_residual(s.bits, book, lsbs, quant, offset, residual))
            throw Failure{"invalid_residual"};
        const auto prediction = (fir.dot() + iir.dot()) >> (fir.order ? fir.shift : iir.shift);
        const auto value = (prediction & -(std::int64_t{1} << quant)) + residual;
        if (value < -8388608 || value > 8388607) throw Failure{"prediction_out_of_range"};
        // Even unfiltered blocks seed later taps. Feedback includes the
        // quantization error, so it can differ from the coded residual.
        fir.push(static_cast<Sample>(value));
        iir.push(static_cast<Sample>(value - prediction));
        return static_cast<Sample>(value);
    }
};

struct Matrix {
    // 31EC can combine 15 fractional bits, a shift of -1 and 3 extra
    // fractional bits for the delta. [-8192, 8192) needs 33 signed bits.
    static constexpr unsigned fourth_precision = 15 + 1 + 3;
    unsigned target{}, precision{}, bypass{}, dither_scale{};
    std::array<std::int64_t, max_channels + 2> coefficients{};
    unsigned mask{}, width{}, scale_bits{}, delta_bits{}, delta_precision{};
    std::array<std::int64_t, max_channels> delta{};

    static std::int64_t coefficient(std::int64_t value) {
        constexpr auto limit = std::int64_t{8192} << fourth_precision;
        if (value < -limit || value >= limit) throw Failure{"matrix_coefficient_range"};
        return value;
    }
};

struct Substream {
    TruehdRestart restart;
    detail::TruehdDither dither;
    unsigned flags{255}, length{8};
    std::array<unsigned, max_channels> quant{};
    std::array<int, max_channels> shift{};
    std::array<Channel, max_channels> channel{};
    std::vector<Matrix> matrices;
    unsigned matrix_count{};
    bool interpolating{};

    // Allocate only rows used since the restart. Inactive rows retain
    // their delta formats if a subsequent block expands the matrix again.
    void set_matrix_count(unsigned count) {
        if (count > matrices.size()) matrices.resize(count);
        matrix_count = count;
    }

    // 31EC updates base and delta descriptions independently by row index.
    // A common precision preserves the previous delta across base changes.
    void fourth_matrix(Syntax& s) {
        if (s.read(1)) {
            if (s.read(1)) {
                set_matrix_count(s.read(4) + 1);
                for (unsigned i = 0; i < matrix_count; ++i) {
                    auto& m = matrices[i];
                    m.target = s.read(4);
                    const auto fraction = s.read(4);
                    const auto shift_code = s.read(3);
                    m.width = fraction + 2;
                    m.precision = Matrix::fourth_precision;
                    m.scale_bits = m.precision + shift_code - 1 - fraction;
                    m.bypass = s.read(2);
                    m.dither_scale = s.read(4);
                    if (m.target > restart.last_matrix_channel) throw Failure{"invalid_matrix"};
                    m.mask = s.read(restart.last_matrix_channel + 1);
                }
            } else if (!matrix_count) {
                throw Failure{"missing_matrix_config"};
            }
            for (unsigned i = 0; i < matrix_count; ++i) {
                auto& m = matrices[i];
                m.coefficients = {};
                for (unsigned j = 0; j <= restart.last_matrix_channel; ++j)
                    if (m.mask & (1U << j))
                        m.coefficients[j] = s.signed_field(m.width) * (std::int64_t{1} << m.scale_bits);
            }
        }
        interpolating = s.read(1) != 0;
        if (!interpolating) {
            for (unsigned i = 0; i < matrix_count; ++i) matrices[i].delta = {};
            return;
        }
        if (!matrix_count) throw Failure{"missing_matrix_config"};
        if (!s.read(1)) return;
        if (s.read(1)) {
            for (unsigned i = 0; i < matrix_count; ++i) {
                auto& m = matrices[i];
                m.delta_bits = s.read(4);
                m.delta_precision = s.read(2);
            }
        }
        for (unsigned i = 0; i < matrix_count; ++i) {
            auto& m = matrices[i];
            m.delta = {};
            if (!m.delta_bits) continue;
            const auto scale = std::int64_t{1} << (m.scale_bits - m.delta_precision);
            for (unsigned j = 0; j <= restart.last_matrix_channel; ++j)
                if (m.mask & (1U << j))
                    m.delta[j] = Matrix::coefficient(s.signed_field(m.delta_bits + 1) * scale);
        }
    }

    unsigned matrix_inputs() const {
        return restart.last_matrix_channel + 1 + (restart.sync_word == 0x31ea ? 2 : 0);
    }

    void read_matrices(Syntax& s) {
        const auto count = s.read(4);
        if (count > 8) throw Failure{"unsupported_matrix_count"};
        set_matrix_count(count);
        for (unsigned i = 0; i < matrix_count; ++i) {
            auto& m = matrices[i];
            m.target = s.read(4);
            m.precision = s.read(4);
            m.bypass = s.read(1);
            if (m.target > restart.last_matrix_channel || m.precision > 14)
                throw Failure{"invalid_matrix"};
            for (unsigned j = 0; j < matrix_inputs(); ++j)
                m.coefficients[j] = s.read(1) ? s.signed_field(m.precision + 2) : 0;
            if (restart.sync_word == 0x31eb) m.dither_scale = s.read(4);
        }
    }

    void parameters(Syntax& s) {
        // Bit zero gates the next presence mask itself. The other seven bits
        // run from block size (MSB) down to the per-channel entropy offset.
        const auto update = [&](unsigned bit) { return (flags & bit) && s.read(1); };
        if (update(0x01)) flags = s.read(8);
        if (update(0x80)) length = s.read(9);
        if (update(0x40)) {
            if (restart.sync_word == 0x31ec) fourth_matrix(s);
            else read_matrices(s);
        }
        if (update(0x20)) {
            for (unsigned i = 0; i <= restart.last_matrix_channel; ++i)
                shift[i] = s.signed_field(4);
        }
        if (update(0x10)) {
            for (unsigned i = 0; i <= restart.last_channel; ++i) quant[i] = s.read(4);
        }
        for (unsigned i = restart.first_channel; i <= restart.last_channel; ++i) {
            if (!s.read(1)) continue;
            auto& ch = channel[i];
            if (update(0x08)) ch.fir.read(s);
            if (update(0x04)) ch.iir.read(s);
            if (ch.fir.order + ch.iir.order > 8) throw Failure{"invalid_filter_order"};
            if (ch.fir.order && ch.iir.order && ch.fir.shift != ch.iir.shift)
                throw Failure{"inconsistent_filter_precision"};
            if (update(0x02)) ch.offset = s.signed_field(15);
            ch.book = s.read(2);
            ch.lsbs = s.read(5);
        }
    }

    void read_row(Syntax& s, Row& row, bool final, unsigned frame, unsigned time_step) {
        std::array<unsigned, max_channels> bypass{};
        for (unsigned i = 0; i < matrix_count; ++i)
            if (matrices[i].bypass) bypass[i] = s.read(matrices[i].bypass);
        for (unsigned i = restart.first_channel; i <= restart.last_channel; ++i)
            row[i] = channel[i].sample(s, quant[i]);

        // Lower presentations contribute unmatrixed samples. Only the selected
        // presentation applies its ordered, in-place matrix operations.
        if (!final) return;
        if (restart.sync_word == 0x31ea) {
            const auto pair = dither.columns(restart.dither_shift);
            std::copy(pair.begin(), pair.end(), row.begin() + restart.last_matrix_channel + 1);
        }
        for (unsigned i = 0; i < matrix_count; ++i) {
            const auto& m = matrices[i];
            std::int64_t acc = 0;
            std::int64_t delta = 0;
            for (unsigned j = 0; j < matrix_inputs(); ++j) {
                acc += std::int64_t{row[j]} * m.coefficients[j];
                if (interpolating) delta += std::int64_t{row[j]} * m.delta[j];
            }
            auto mixed = acc >> m.precision;
            if (interpolating || m.dither_scale) {
                // Round the delta dot product down before the Q16 time step.
                // Only the positive fraction of the base enters this sum.
                // Its lower bits cannot carry into the final floor.
                const auto fraction = acc & ((std::int64_t{1} << m.precision) - 1);
                const auto tick = time_step * frame;
                const auto noise = dither.q16(matrix_count - i, frame, m.dither_scale);
                mixed += (((fraction << 16) >> m.precision) + noise + (delta >> m.precision) * tick) >> 16;
            }
            const auto step = std::int64_t{1} << quant[m.target];
            const auto value = (mixed & -step) + bypass[i];
            if (value < -8388608 || value > 8388607) throw Failure{"matrix_out_of_range"};
            row[m.target] = static_cast<Sample>(value);
        }
        for (unsigned i = 0; i <= restart.last_matrix_channel; ++i) {
            const auto sample = std::int64_t{row[i]};
            const auto value = shift[i] < 0 ? sample >> -shift[i] : sample * (1 << shift[i]);
            if (value < -8388608 || value > 8388607) throw Failure{"output_out_of_range"};
            row[i] = static_cast<Sample>(value);
        }
    }

    // Parse terminators only at a verified block boundary. Their bit patterns
    // can also occur inside residual data (§4.6).
    std::optional<unsigned> decode(std::span<const std::uint8_t> data, bool major, bool final, std::span<Row> samples) {
        Syntax s{BitReader(data)};
        if (major && !s.bits.skip(restart.block_header_bit)) throw Failure{"short_restart"};
        if (final && restart.sync_word != 0x31ea) dither.fill_pool();
        // Interpolation spans the nominal AU, including both blocks and
        // any final padding. Its Q16 increment is 1638 at 48 kHz and 819 at 96 kHz.
        const auto time_step = (1u << 16) / static_cast<unsigned>(samples.size());
        unsigned frames = 0;
        const unsigned limit = restart.sync_word == 0x31ea ? 4 : 2; // §4.6.1
        for (unsigned block = 0;; ++block) {
            if (block >= limit) throw Failure{"too_many_blocks"};
            if (major && !block) parameters(s);
            else if (s.read(1)) {
                if (s.read(1)) throw Failure{"unexpected_restart"};
                parameters(s);
            }
            if (length < 8 || length > samples.size() - frames) throw Failure{"bad_block_size"};
            for (unsigned i = 0; i < length; ++i, ++frames) read_row(s, samples[frames], final, frames, time_step);
            if (s.read(1)) break;
        }
        if (frames != samples.size()) throw Failure{"incomplete_frame"};
        if (interpolating) {
            // Only the final block's matrix advances at the AU boundary.
            for (unsigned i = 0; i < matrix_count; ++i) {
                auto& m = matrices[i];
                for (unsigned j = 0; j <= restart.last_matrix_channel; ++j)
                    m.coefficients[j] = Matrix::coefficient(m.coefficients[j] + m.delta[j]);
            }
        }
        const auto padding = static_cast<unsigned>((16 - s.bits.position() % 16) % 16);
        if (s.read(padding)) throw Failure{"block_padding"};
        if (s.bits.remaining_bits() == 0) return std::nullopt;
        if (s.bits.remaining_bits() != 32 || s.read(18) != 0x348d3) throw Failure{"bad_terminator"};
        const bool padded = s.read(1);
        const auto value = s.read(13);
        if ((padded && value >= frames) || (!padded && value != 0x1234)) throw Failure{"bad_tail"};
        return padded ? value : 0;
    }
};

struct Selection {
    unsigned index{}, mask{};
    std::span<const SpeakerRole> speakers{};
    unsigned last() const { return static_cast<unsigned>(std::bit_width(mask)) - 1; }
};

// Tables 7, 10 and 11 share the first five group widths. Bits 0, 3..6,
// 9 and 10 describe pairs. Flag 11 changes the identity of group 4.
constexpr unsigned bed_width(unsigned groups) {
    return static_cast<unsigned>(std::popcount(groups) + std::popcount(groups & 0x679U));
}

constexpr bool valid_eight_channel_bed(unsigned groups, bool top_side) {
    const auto width = bed_width(groups);
    return width <= 8 && (!top_side || (groups < 32 && width > 6)); // Table 12
}

// The result view must survive decoder reset, copying and destruction.
// Store only the L/R-based layouts that fit in eight channels.
template <bool TopSide>
std::span<const SpeakerRole> compatibility_bed(unsigned groups) {
    using enum SpeakerRole;
    struct Layout {
        unsigned groups;
        std::array<SpeakerRole, 8> roles;
    };
    constexpr unsigned limit = TopSide ? 32 : 8192;
    constexpr unsigned count = [] {
        unsigned n = 0;
        for (unsigned bits = 1; bits < limit; bits += 2)
            if (valid_eight_channel_bed(bits, TopSide)) ++n;
        return n;
    }();
    static const auto layouts = [] {
        std::array<Layout, count> rows{};
        unsigned n = 0;
        for (unsigned bits = 1; bits < limit; bits += 2) {
            if (!valid_eight_channel_bed(bits, TopSide)) continue;
            auto& row = rows[n++];
            row.groups = bits;
            auto out = row.roles.begin();
            const auto add = [&](unsigned bit, SpeakerRole first, SpeakerRole second = custom) {
                if (!(bits & (1U << bit))) return;
                *out++ = first;
                if (second != custom) *out++ = second;
            };
            add(0, front_left, front_right);
            add(1, centre);
            add(2, lfe);
            if (bits & 0x40) add(3, side_left, side_right);
            else add(3, surround_left, surround_right);
            if constexpr (TopSide) add(4, top_side_left, top_side_right);
            else add(4, top_front_left, top_front_right);
            add(5, front_left_of_centre, front_right_of_centre);
            add(6, rear_left, rear_right);
            add(7, back_centre);
            add(8, top_centre);
            add(9, surround_direct_left, surround_direct_right);
            add(10, wide_left, wide_right);
            add(11, top_front_centre);
            add(12, lfe2);
        }
        return rows;
    }();
    const auto row = std::ranges::lower_bound(layouts, groups, {}, &Layout::groups);
    if (row == layouts.end() || row->groups != groups) throw Failure{"unsupported_layout"};
    return std::span(row->roles).first(bed_width(groups));
}

// FFmpeg 9.1 writes a shared 4.0/4.1 bed into the five- and thirteen-bit
// assignments. Only the wider field can carry Table 10's back centre.
// Resolve the physical bed once, including when the copy is selected.
unsigned six_channel_bed(const TruehdPresentations& map, const TruehdUnit& unit) {
    const auto six = map.six_channel_assignment;
    const auto eight = map.eight_channel_assignment;
    constexpr unsigned fronts = 3, lfe = 4, back_centre = 1u << 7;
    if (map.substreams == 2 && map.masks[2] == 3 && (six & ~lfe) == fronts &&
        eight == (six | back_centre) && unit.restart[1].last_channel + 1 == bed_width(eight))
        return eight;
    return six;
}

// The 8-channel presentation can be a copy, an independent substream, or
// a combination. Select by dependency bits, not by physical substream count.
Selection select(const TruehdPresentations& map, TruehdPresentation requested, unsigned six) {
    using enum SpeakerRole;
    static constexpr SpeakerRole mono[]{centre};
    static constexpr SpeakerRole stereo[]{front_left, front_right};
    if (requested == TruehdPresentation::fourth) {
        if (map.sample_rate != 48000 && map.sample_rate != 96000)
            throw Failure{"unsupported_fourth_sample_rate"};
        if (!map.masks[3]) throw Failure{"missing_fourth_presentation"};
        return {3, map.masks[3], {}};
    }
    const auto index = requested == TruehdPresentation::automatic
                           ? map.substreams - 1
                           : static_cast<unsigned>(requested);
    if (index > 2) throw Failure{"unsupported_presentation"};
    const auto mask = map.masks[index];
    if (requested == TruehdPresentation::automatic && !(mask & (1U << index)))
        throw Failure{"unsupported_presentation"};

    if (!map.standard_layout) throw Failure{"unsupported_layout"};
    // Tables 7, 10 and 11. Copied presentations must describe the same speakers.
    if (map.masks[1] == 1 && six != (map.mono ? 2U : 1U))
        throw Failure{"inconsistent_layout"};
    if (map.masks[2] < 4) {
        const auto source = map.masks[2] == 1 ? (map.mono ? 2U : 1U) : six;
        if (map.top_side_assignment || map.eight_channel_assignment != source)
            throw Failure{"inconsistent_layout"};
    }
    if (mask == 1) {
        if (map.mono) return {index, mask, mono};
        return {index, mask, stereo};
    }
    if (mask < 4) return {index, mask, compatibility_bed<false>(six)};
    const auto groups = map.eight_channel_assignment;
    return {index, mask, map.top_side_assignment ? compatibility_bed<true>(groups) : compatibility_bed<false>(groups)};
}
} // namespace

struct TruehdDecoder::State {
    TruehdProbe probe;
    OamdDecoder metadata;
    std::array<Substream, 4> streams{};
    Selection selected;
    std::vector<OamdSlot> slots;
    bool terminated{};
    std::string_view error;
    std::uint64_t error_offset{};
    std::uint32_t check{};

    void initialize(const TruehdUnit& unit, TruehdPresentation requested) {
        const auto& map = probe.presentations();
        const auto six = six_channel_bed(map, unit);
        const auto next = select(map, requested, six);
        const auto last = next.last();
        const bool fourth = next.index == 3;
        const auto channels = fourth ? map.fourth.size() : next.speakers.size();
        if (selected.mask) {
            if (selected.index != next.index || !std::ranges::equal(selected.speakers, next.speakers) ||
                (fourth && slots != map.fourth))
                throw Failure{"layout_changed"};
            // Only a continuous interval has a predecessor to check.
            const auto folded = check ^ (check >> 16);
            if (((folded ^ (folded >> 8)) & 255) != unit.restart[last].previous_check)
                throw Failure{"lossless_check"};
        }
        check = 0;
        unsigned covered = 0;
        for (unsigned i = 0; i <= last; ++i) {
            if (!(next.mask & (1U << i))) continue;
            const auto& r = unit.restart[i];
            const auto end = r.last_channel + 1;
            if (r.error_protect || r.first_channel != covered || end <= covered ||
                end > channels || r.last_matrix_channel != r.last_channel)
                throw Failure{"unsupported_restart"};
            if (i == 0 && end != (map.mono ? 1U : 2U)) throw Failure{"inconsistent_layout"};
            if (i == 1 && (next.mask & 3) == map.masks[1]) {
                // The extended back-centre assignment shares the L/R pair
                // of substream 0. Reading that substream alone is independent.
                if (six != map.six_channel_assignment && covered != 2) throw Failure{"inconsistent_layout"};
                // Table 7 note 2 limits the shared prefix even in a wider presentation.
                const auto width = bed_width(six);
                if (width > 6 || end != width) throw Failure{"inconsistent_layout"};
            }
            if (i == 2 && fourth && (next.mask & 7) == map.masks[2]) {
                // Check the shared prefix before appending 31EC columns.
                const auto groups = map.eight_channel_assignment;
                if (end != bed_width(groups) || !valid_eight_channel_bed(groups, map.top_side_assignment))
                    throw Failure{"inconsistent_layout"};
            }
            std::array<bool, max_channels> assigned{};
            for (unsigned j = 0; j < end; ++j) {
                const auto index = r.assignment[j];
                if (index >= end || assigned[index]) throw Failure{"channel_assignment"};
                assigned[index] = true;
            }
            streams[i] = {};
            streams[i].restart = r;
            streams[i].dither.reset(r.dither_seed, map.samples_per_unit);
            covered = end;
        }
        if (covered != channels) throw Failure{"incomplete_presentation"};
        if (fourth) slots = map.fourth;
        selected = next;
    }

    void decode(const TruehdUnit& unit, TruehdPcmResult& result, TruehdPresentation requested) {
        if (unit.major) initialize(unit, requested);
        const auto& map = probe.presentations();
        std::array<Row, TruehdPcmResult::max_frames> storage{};
        const auto samples = std::span(storage).first(map.samples_per_unit);
        std::optional<unsigned> tail;
        const auto first = static_cast<unsigned>(std::countr_zero(selected.mask));
        const auto last = selected.last();
        for (unsigned i = first; i <= last; ++i) {
            if (!(selected.mask & (1U << i))) continue;
            const auto trim = streams[i].decode(unit.segments[i], unit.major, i == last, samples);
            if (i != first && trim != tail) throw Failure{"inconsistent_tail"};
            tail = trim;
        }
        result.uninterpreted_extra = !map.evolution && !unit.extra_data.empty();
        if (selected.index == 3) {
            auto parsed = read_truehd_metadata(map, unit, metadata);
            if (!parsed.error.empty()) throw Failure{parsed.error};
            result.oamd = std::move(parsed.oamd);
        }
        terminated = tail.has_value();
        result.sample_rate = map.sample_rate;
        result.frames = map.samples_per_unit - tail.value_or(0);
        result.speakers = selected.speakers;
        result.fourth_slots = slots;
        result.channels = static_cast<unsigned>(slots.empty() ? selected.speakers.size() : slots.size());
        result.presentation = selected.index;
        result.substream_mask = selected.mask;
        result.output_sample = unit.output_sample;
        const auto& assignment = streams[last].restart.assignment;
        for (unsigned i = 0; i < result.frames; ++i) {
            for (unsigned j = 0; j < result.channels; ++j) {
                // lossless_check uses shifted matrix columns before ch_assign.
                const auto sample = samples[i][j];
                // Byte folding repeats every eight columns. Reduce the shift
                // before the 32-bit XOR to preserve high bits of columns 9..15.
                check ^= (static_cast<std::uint32_t>(sample) & 0xffffffU) << (j % 8);
                result.pcm[i * result.channels + assignment[j]] = sample;
            }
        }
    }
};

TruehdDecoder::TruehdDecoder() : TruehdDecoder(TruehdPresentation::automatic) {}
TruehdDecoder::TruehdDecoder(TruehdPresentation presentation)
    : state_(std::make_unique<State>()), presentation_(presentation) {}
TruehdDecoder::TruehdDecoder(const TruehdDecoder& other)
    : state_(std::make_unique<State>(*other.state_)), presentation_(other.presentation_) {}
TruehdDecoder::~TruehdDecoder() = default;

TruehdPcmResult TruehdDecoder::push(std::span<const std::uint8_t> bytes) {
    auto& state = *state_;
    if (state.terminated && !bytes.empty() && state.error.empty()) state.error = "data_after_terminator";
    if (!state.error.empty()) return {TruehdStatus::error, 0, state.error_offset, state.error};
    const auto input = state.probe.push(bytes);
    TruehdPcmResult result{input.status, input.consumed_bytes, input.byte_offset, input.error};
    if (input.status == TruehdStatus::unit_ready) {
        try {
            state.decode(input.unit, result, presentation_);
            if (state.terminated) state.error_offset = input.byte_offset + input.unit.byte_count;
        } catch (const Failure& failure) {
            state.error_offset = input.byte_offset;
            result.status = TruehdStatus::error;
            result.error = state.error = failure.reason;
        }
    }
    return result;
}

TruehdPcmResult TruehdDecoder::finish() noexcept {
    const auto end = state_->probe.finish();
    if (!state_->error.empty()) return {TruehdStatus::error, 0, state_->error_offset, state_->error};
    return {end.status, 0, end.byte_offset, end.error};
}

void TruehdDecoder::reset() noexcept { *state_ = {}; }
} // namespace ooa
