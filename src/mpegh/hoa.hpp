// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "../hoa_basis.hpp"
#include <ooa/bit_reader.hpp>

#ifdef OOA_HAVE_MPEGH_HOA_HUFFMAN
#include <ooa_mpegh_hoa_huffman.hpp>
#endif
#ifdef OOA_HAVE_MPEGH_HOA_CODEBOOK
#include <ooa_mpegh_hoa_codebook.hpp>
#endif

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <iterator>
#include <limits>
#include <numbers>
#include <numeric>
#include <span>
#include <string_view>
#include <vector>

namespace ooa::mpegh {

// Single-layer HOA. Reassignable transports precede the fixed virtual
// loudspeakers. The reconstructed components are ACN/N3D.
class HoaAmbience {
public:
    using Grid = std::span<const std::array<double, 3>>;
    [[nodiscard]] unsigned order() const noexcept { return order_; }
    [[nodiscard]] unsigned channels() const noexcept { return channels_; }
    [[nodiscard]] unsigned extra_channels() const noexcept { return channels_ - transports_; }

    // Both readers are bounded by the corresponding extension's byte count.
    [[nodiscard]] std::string_view configure(BitReader bits, unsigned profile_level,
                                             unsigned transports, Grid grid, bool vectors = false) try {
        // ISO/IEC 23008-3:2019/Amd.1, Table 188. For orders 1–3 both
        // escapedValue fields end after their first three bits.
        const auto order = read(bits, 3);
        if (order < 1 || order > 3 || (profile_level == 11 && order > 2)) return "unsupported MPEG-H HOA order";
        const auto count = (order + 1) * (order + 1);
        if (read(bits, 1) || read(bits, 1)) return "unsupported MPEG-H screen-relative or near-field HOA";
        const auto coded_minimum = read(bits, 3);
        if ((!coded_minimum && !vectors) || coded_minimum > order + 1 || !read(bits, 1))
            return "unsupported MPEG-H HOA ambient order or layers";
        // A coded minimum of zero means MinAmbHoaOrder = -1: no fixed slots.
        const auto gap = order + 1 - coded_minimum;
        const auto ambient = coded_minimum * coded_minimum;
        if (transports > count || transports < ambient || (gap && transports == ambient))
            return "unsupported MPEG-H HOA transport channel count";
        constexpr unsigned times[]{0, 64, 128, 256, 384, 512, 768, 1024};
        const auto interpolation = times[read(bits, 3)];
        const bool cosine = read(bits, 1);
        const auto vector_mode = read(bits, 2);
        if (vector_mode == 3) return "invalid MPEG-H HOA vector length";
        const auto maximum = read(bits, 3);
        if (read(bits, 2) == 3) return "invalid MPEG-H HOA frame length";
        unsigned diff = 0;
        if (gap) {
            diff = read(bits, ceil_log2(gap + 1));
            if (diff > gap) return "invalid MPEG-H HOA additional ambient order";
            // ISO/IEC 23008-9:2023 §5.18.9 specifies a strict upper bound.
            if (diff == gap) return "unsupported MPEG-H HOA full ambient order extension";
            if (!diff && grid.empty() && !vectors) return "unsupported MPEG-H HOA directional transports";
        }
        const auto count_bits = read(bits, ceil_log2(ceil_log2(count + 1))); // NumVVecVqElementsBits
        if (coded_minimum == 2 && read(bits, 1)) return "unsupported MPEG-H HOA phase decorrelation";
        // ISO/IEC 23008-9:2023 §5.34.2.16. Both fields encode value minus one.
        const auto prediction = read(bits, 2);
        if ((profile_level == 11 && prediction > 1) || (profile_level == 12 && prediction > 2))
            return "invalid MPEG-H HOA prediction count for level";
        const auto gain_bits = read(bits, 4) + 1;
        if (read(bits, 2) || read(bits, 2)) return "unsupported MPEG-H HOA subbands";
        padding(bits);
        order_ = order;
        channels_ = count;
        transports_ = transports;
        grid_ = grid;
        vectors_ = vectors;
        slots_.resize(transports - ambient);
        fixed_ = ambient;
        additional_ = (coded_minimum + diff) * (coded_minimum + diff) - ambient;
        matrix_ = projection(coded_minimum ? coded_minimum - 1 : 0);
        prediction_sources_ = prediction + 1;
        prediction_bits_ = gain_bits;
        vector_mode_ = vector_mode;
        count_bits_ = count_bits;
        interpolation_ = interpolation;
        cosine_ = cosine;
        max_exp_ = static_cast<int>(maximum);
        // The minimum exponent is -ceil(log2(1.5 * count)).
        const auto bias = ceil_log2((3 * count + 1) / 2);
        bias_ = static_cast<int>(bias);
        exp_bits_ = ceil_log2(maximum + bias + 1);
        reset();
        return {};
    } catch (std::string_view message) {
        return message;
    }

    // Called after the core syntax and the outer AU padding have passed.
    // The first AU after entry/reset is independent, as enforced by FdDecoder.
    void decode(BitReader bits, bool independent) {
        using namespace std::string_view_literals;
        const bool absolute = read(bits, 1);
        if (independent && !absolute) throw "invalid differential MPEG-H HOA entry"sv;
        auto next = gains_;
        std::array<Assignment, max_channels> assignments;
        AmbientState assigned{};
        std::array<unsigned, max_channels> directions;
        unsigned direction_count = 0;
        bool has_vector = false;
        for (unsigned ch = 0; ch < transports_; ++ch) {
            if (ch < slots_.size()) {
                const auto a = assignment(bits, absolute, slots_[ch].current);
                if (a.kind == Kind::ambient) {
                    if (assigned[a.index] != Transition::none)
                        throw "unsupported duplicate MPEG-H HOA ambient assignment"sv;
                    assigned[a.index] = a.transition;
                }
                if (a.kind == Kind::direction) directions[direction_count++] = ch;
                has_vector |= a.kind == Kind::vector;
                assignments[ch] = a;
            }
            auto& gain = next[ch];
            const int previous = absolute ? static_cast<int>(read(bits, exp_bits_)) - bias_ : gain.last;
            int zeros = 0;
            while (!read(bits, 1)) {
                if (++zeros > 7) throw "unsupported MPEG-H HOA gain change"sv;
            }
            // Unary 1, 01, 001, 0001, ... represent 0, -1, +1, +2, ...
            const int delta = zeros == 0 ? 0 : zeros == 1 ? -1 : zeros - 1;
            const int last = previous - delta;
            if (previous > max_exp_ || last > max_exp_ || last < -bias_)
                throw "unsupported MPEG-H HOA gain range"sv;
            const bool immediate = read(bits, 1);
            gain = {immediate ? last : previous, last};
        }
        // VVectorData follows all gain words, in vector transport order.
        // The mask for a vector can depend on a later ambient slot.
        std::array<Row, max_channels> columns{};
        if (has_vector) {
            for (std::size_t ch = 0; ch < slots_.size(); ++ch) {
                const auto& a = assignments[ch];
                if (a.kind == Kind::vector) columns[ch] = read_vector(bits, a, assigned, slots_[ch]);
            }
        }
        // Vector and prediction columns occupy disjoint transport slots.
        const bool prediction = direction_count && read(bits, 1) &&
            read_prediction(bits, std::span(directions).first(direction_count), columns);
        padding(bits);
        gains_ = next;
        had_prediction_ = has_prediction_;
        has_prediction_ = prediction;
        // An absolute header refreshes the gain, not the interpolation history.
        for (std::size_t ch = 0; ch < slots_.size(); ++ch)
            update(slots_[ch], assignments[ch], &columns[ch]);
        ambient_state_ = assigned;
        has_vector_ = has_vector;
    }

    // OOA completion-AU timing. Finish the preceding transitions once,
    // then keep the resulting bindings and gains until a block completes.
    void hold() noexcept {
        for (auto& g : gains_) g.first = g.last;
        had_prediction_ = has_prediction_;
        AmbientState held{};
        for (auto& slot : slots_) {
            auto next = slot.current;
            if (next.kind == Kind::ambient) {
                if (next.transition == Transition::leaving) next = {};
                else held[next.index] = next.transition = Transition::continuing;
            } else if (next.kind == Kind::vector) {
                next.transition = Transition::continuing;
            }
            update(slot, next, nullptr);
        }
        // update() still needs the old ambient mask for the vector endpoints.
        ambient_state_ = held;
    }

    // In-place on one complete 1024-sample interleaved AU, before truncation.
    void synthesize(std::span<float> interleaved) const noexcept {
        constexpr double a = std::numbers::sqrt2;
        constexpr double b = std::numbers::sqrt3;
        // FD reserves the full ACN width after speaker and dry object signals.
        // Read all transport slots before replacing them in this sample.
        const auto stride = interleaved.size() / 1024;
        const auto prefix = stride - channels_;
        for (unsigned i = 0; i < 1024; ++i) {
            auto* frame = interleaved.data() + stride * i + prefix;
            const double window = 0.75 + 0.25 * std::cos(std::numbers::pi * i / 1023.);
            Row input;
            for (unsigned ch = 0; ch < transports_; ++ch) {
                const auto& g = gains_[ch];
                double value = std::ldexp(static_cast<double>(frame[ch]), -g.first);
                if (g.last != g.first) value *= std::pow(window, g.last - g.first);
                input[ch] = value;
            }
            Row mixed{};
            const auto ambient = std::span(input).subspan(slots_.size(), fixed_);
            if (ambient.size() == 1) {
                mixed[0] = ambient[0];
            } else if (ambient.size() == 4) {
                // Tetrahedron: zenith, then sin(elevation)=-1/3 at azimuths
                // 0, +120, -120 degrees. N3D basis [1, sqrt(3) * (y,z,x)].
                const double top = ambient[0], front = ambient[1], left = ambient[2], right = ambient[3];
                const auto lower = front + left + right;
                mixed[0] = top + lower;
                mixed[1] = a * (left - right);
                mixed[2] = b * top - lower / b;
                mixed[3] = a / b * (2. * front - left - right);
            } else {
                for (unsigned acn = 0; acn < ambient.size(); ++acn)
                    mixed[acn] = std::inner_product(ambient.begin(), ambient.end(), matrix_[acn].begin(), 0.);
            }
            if (!slots_.empty()) {
                const double fade = 0.5 - 0.5 * std::cos(std::numbers::pi * i / 1024.);
                const double vector_fade = has_vector_ ? vector_weight(i) : 0.;
                for (std::size_t ch = 0; ch < slots_.size(); ++ch) {
                    const auto& slot = slots_[ch];
                    if (slot.current.kind == Kind::ambient) {
                        // Even in transition frames the transport is the ACN
                        // residual itself, with no extra window.
                        mixed[slot.current.index] += input[ch];
                    } else if (slot.switched) {
                        // Both columns act on this frame's transport. The
                        // incoming type determines the complementary windows.
                        const bool to_vector = slot.current.kind == Kind::vector;
                        const auto& direction = to_vector ? slot.from : slot.to;
                        const auto& vector = to_vector ? slot.to : slot.from;
                        const double v = to_vector ? vector_fade : 1. - fade;
                        for (unsigned k = 0; k < channels_; ++k)
                            mixed[k] += input[ch] * ((1. - v) * direction[k] +
                                                     v * vector_gain(k, fade) * vector[k]);
                    } else if (slot.current.kind == Kind::direction) {
                        for (unsigned acn = 0; acn < channels_; ++acn)
                            mixed[acn] += input[ch] * (slot.from[acn] + fade * (slot.to[acn] - slot.from[acn]));
                    } else if (slot.current.kind == Kind::vector) {
                        for (unsigned k = vector_start(); k < channels_; ++k) {
                            const double value = slot.from[k] + vector_fade * (slot.to[k] - slot.from[k]);
                            mixed[k] += input[ch] * (vector_gain(k, fade) * value);
                        }
                    }
                }
                if (had_prediction_ || has_prediction_) add_prediction(mixed, input, fade);
            }
            for (unsigned acn = 0; acn < channels_; ++acn) frame[acn] = static_cast<float>(mixed[acn]);
        }
    }

    void reset() noexcept {
        gains_ = {};
        ambient_state_ = {};
        has_vector_ = false;
        had_prediction_ = has_prediction_ = false;
        for (auto& slot : slots_) slot = {};
    }

private:
    static constexpr unsigned max_channels = 16;
    using Row = std::array<double, max_channels>;
    struct Gain { int first, last; };
    enum class Kind { empty, direction, ambient, vector };
    enum class Transition { none, continuing, entering, leaving };
    using AmbientState = std::array<Transition, max_channels>;
    struct Quantizer {
        unsigned bits{5};
        unsigned book{}, count{}; // Quantized vectors (4).
        bool predict{}, by_order{}; // Huffman scalars (6–15).
    };
    struct Assignment {
        Kind kind{};
        unsigned index{};
        Transition transition{};
        Quantizer quantizer{};
    };
    struct Slot {
        Assignment current;
        bool switched{};
        Row from{}, to{};
        Row previous_prediction{}, prediction{};
    };
    std::array<Gain, max_channels> gains_{};
    AmbientState ambient_state_{};
    Grid grid_;
    std::vector<Slot> slots_;
    std::span<const Row> matrix_;
    unsigned order_{}, channels_{}, transports_{}, fixed_{}, additional_{}, exp_bits_{};
    unsigned vector_mode_{}, count_bits_{}, interpolation_{};
    unsigned prediction_sources_{}, prediction_bits_{};
    bool vectors_{}, cosine_{}, has_vector_{};
    bool had_prediction_{}, has_prediction_{};
    int max_exp_{}, bias_{};

    struct Direction { double azimuth, elevation; };

    static Row column(unsigned order, Direction direction) noexcept {
        Row scratch, values{};
        const detail::N3dBasis basis(order, direction.azimuth, direction.elevation, scratch);
        unsigned acn = 0;
        for (int n = 0; n <= static_cast<int>(order); ++n)
            for (int m = -n; m <= n; ++m) values[acn++] = basis(static_cast<unsigned>(n), m);
        return values;
    }

    unsigned vector_start() const noexcept { return vector_mode_ ? fixed_ : 0; }

    Row grid_column(unsigned index) const noexcept {
        const auto& [x, y, z] = grid_[index];
        constexpr double degrees = 180 / std::numbers::pi;
        return column(order_, {std::atan2(y, x) * degrees, std::atan2(z, std::hypot(x, y)) * degrees});
    }

    // HOAPredictionInfo: the list and the bitmap select the same set of
    // virtual loudspeakers. Source ordinals always follow ascending target ID.
    bool read_prediction(BitReader& bits, std::span<const unsigned> directions,
                         std::array<Row, max_channels>& columns) const {
        using namespace std::string_view_literals;
        std::array<bool, max_channels> active{};
        if (read(bits, 1)) {
            const auto width = ceil_log2(channels_);
            // Largest m for which m IDs plus their count beat the bitmap.
            unsigned m = 1;
            while ((m + 1) * width + ceil_log2(m + 1) < channels_) ++m;
            const unsigned count = read(bits, ceil_log2(m)) + 1;
            for (unsigned i = 0; i < count; ++i) {
                const auto id = read(bits, width);
                if (id >= channels_ || active[id]) throw "invalid MPEG-H HOA prediction target"sv;
                active[id] = true;
            }
        } else {
            for (unsigned id = 0; id < channels_; ++id) active[id] = read(bits, 1);
        }

        // Source IDs precede all gain words. Zero entries may stand anywhere
        // among a target's K entries. Each nonzero entry owns the next gain
        // word, in ascending target ID and then entry order. The ordinal
        // counts this AU's direction slots in transport order, so it is
        // resolved to the transport slot here: the prediction column follows
        // the transport across AUs, whatever its ordinal or entry position.
        struct Term { unsigned id, channel; };
        std::array<Term, 4 * max_channels> terms;
        unsigned count = 0;
        const auto width = ceil_log2(static_cast<unsigned>(directions.size()) + 1);
        bool any = false;
        for (unsigned id = 0; id < channels_; ++id) {
            if (!active[id]) continue;
            any = true;
            for (unsigned i = 0; i < prediction_sources_; ++i) {
                const auto source = read(bits, width);
                if (source > directions.size()) throw "invalid MPEG-H HOA prediction source"sv;
                if (source) terms[count++] = {id, directions[source - 1]};
            }
        }

        // Project once per AU. The prediction grid has order N even when
        // the fixed ambient group uses a smaller projection.
        const auto basis = projection(order_);
        // PredGains is a b-bit two's complement integer q, so every code is
        // valid and the gains (q + 1/2) / 2^(b-1) are symmetric about zero.
        const auto scale = 1 << (prediction_bits_ - 1);
        for (unsigned i = 0; i < count; ++i) {
            const auto code = static_cast<int>(read(bits, prediction_bits_));
            const auto q = code >= scale ? code - 2 * scale : code;
            const auto gain = (q + .5) / scale;
            const auto [id, channel] = terms[i];
            for (unsigned k = 0; k < channels_; ++k) columns[channel][k] += gain * basis[k][id];
        }
        return any;
    }

    void add_prediction(Row& mixed, const Row& input, double fade) const noexcept {
        for (unsigned k = 0; k < channels_; ++k) {
            const auto state = ambient_state_[k];
            if (state == Transition::continuing) continue;
            double value = 0.;
            for (std::size_t ch = 0; ch < slots_.size(); ++ch) {
                const auto& slot = slots_[ch];
                const auto old = slot.previous_prediction[k];
                value += input[ch] * (old + fade * (slot.prediction[k] - old));
            }
            // An additional ambient ACN takes over from the predicted
            // component, independently of the direct and vector columns.
            if (state == Transition::entering && has_prediction_) value *= 1. - fade;
            if (state == Transition::leaving && had_prediction_) value *= fade;
            mixed[k] += value;
        }
    }

#ifdef OOA_HAVE_MPEGH_HOA_CODEBOOK
    // ISO/IEC 23008-9:2023 §5.19.6. Dictionary indices in the bitstream
    // are zero-based, unlike a direction slot's ActiveDirsIds.
    Row read_atom(BitReader& bits, unsigned book) const {
        using namespace std::string_view_literals;
        const auto index = read(bits, book == 0 ? 10 : book == 7 ? ceil_log2(channels_) : 6);
        if (book == 0) {
            if (index >= grid_.size()) throw "invalid MPEG-H HOA grid vector index"sv;
            return grid_column(index);
        }
        if (book == 1 || book == 2) {
            if (index >= std::size(hoa_speakers)) throw "invalid MPEG-H HOA speaker vector index"sv;
            return column(order_, {hoa_speakers[index][0], hoa_speakers[index][1]});
        }
        if (book == 3) return column(order_, {(index + .745) * (360. / 64.), 0.});
        if (index >= channels_) throw "invalid MPEG-H HOA virtual vector index"sv;
        const auto* atom = order_ == 1 ? hoa_virtual_1[index] :
                           order_ == 2 ? hoa_virtual_2[index] : hoa_virtual_3[index];
        Row out{};
        std::copy_n(atom, channels_, out.begin());
        return out;
    }

    Row read_codebook(BitReader& bits, Quantizer q) const {
        using namespace std::string_view_literals;
        const auto* weights = q.count > 1 ? hoa_weights[read(bits, 8)] : nullptr;
        Row sum{};
        double mass = 0.;
        for (unsigned i = 0; i < q.count; ++i) {
            const auto atom = read_atom(bits, q.book);
            // After eight entries the last pair of magnitudes repeats.
            const double magnitude = weights ? weights[i < 8 ? i : 6 + i % 2] : 1.;
            const double gain = read(bits, 1) ? magnitude : -magnitude;
            mass += magnitude;
            for (unsigned k = 0; k < channels_; ++k) sum[k] += gain * atom[k];
        }
        // Normalize over all ACNs before removing ambient components.
        // Book 2 retains the absolute scale of the weighted speaker sum.
        if (weights && q.book != 2) {
            const double norm = std::sqrt(std::inner_product(sum.begin(), sum.end(), sum.begin(), 0.));
            // Opposite entries can cancel, leaving only summation error.
            const double target = order_ + 1;
            if (norm <= std::numeric_limits<double>::epsilon() * q.count * mass * target)
                throw "invalid MPEG-H HOA cancelling vector"sv;
            for (unsigned k = 0; k < channels_; ++k) sum[k] *= target / norm;
        }
        return sum;
    }
#endif

#ifdef OOA_HAVE_MPEGH_HOA_HUFFMAN
    // ISO/IEC 23008-3 Tables F.15–F.24. Each leaf identifies a magnitude
    // class. Nonzero classes carry a sign and the low bits of the magnitude.
    static int read_residual(BitReader& bits, Quantizer q, unsigned acn) {
        const auto book = q.by_order ? (acn < 4 ? 0 : acn < 9 ? 1 : 2) : (q.predict ? 3 : 4);
        const auto& tree = hoa_huffman[q.bits - 6][book];
        int edge = 0;
        while (edge >= 0) edge = tree[edge][read(bits, 1)];
        const auto width = static_cast<unsigned>(-edge - 1);
        if (!width) return 0;
        const bool positive = read(bits, 1);
        const int magnitude = static_cast<int>((1u << (width - 1)) | read(bits, width - 1));
        return positive ? magnitude : -magnitude;
    }
#endif

    Row read_vector(BitReader& bits, const Assignment& vector, const AmbientState& ambient,
                    [[maybe_unused]] const Slot& prior) const {
        const auto omitted = [&](unsigned k) {
            return vector_mode_ == 1 && (ambient[k] == Transition::continuing ||
                (ambient[k] == Transition::entering && vector.transition == Transition::entering));
        };
#ifdef OOA_HAVE_MPEGH_HOA_CODEBOOK
        if (vector.quantizer.bits == 4) {
            auto values = read_codebook(bits, vector.quantizer);
            for (unsigned k = 0; k < channels_; ++k)
                if (k < vector_start() || omitted(k)) values[k] = 0.;
            return values;
        }
#endif
        Row values{};
        for (unsigned k = vector_start(); k < channels_; ++k) {
            if (omitted(k)) continue;
#ifdef OOA_HAVE_MPEGH_HOA_HUFFMAN
            const auto q = vector.quantizer;
            if (q.bits >= 6) {
                const double step = static_cast<double>(order_ + 1) / (1u << (q.bits - 1));
                values[k] = step * read_residual(bits, q, k);
                // Predict the transmitted endpoint, before any ambient fade.
                if (q.predict && prior.current.kind == Kind::vector) {
                    double base = prior.to[k];
                    // Codebook synthesis retains its full precision. Only
                    // the predictor uses the even numerator on the Q15 grid.
                    if (prior.current.quantizer.bits == 4) {
                        const double unit = (order_ + 1) / 16384.;
                        base = std::floor(base / unit + .5) * unit;
                    }
                    values[k] += base;
                }
                continue;
            }
#endif
            values[k] = (order_ + 1) * (static_cast<double>(read(bits, 8)) / 128. - 1.);
        }
        return values;
    }

    double vector_gain(unsigned acn, double fade) const noexcept {
        if (vector_mode_ == 1) {
            if (ambient_state_[acn] == Transition::entering) return 1. - fade;
            if (ambient_state_[acn] == Transition::leaving) return fade;
        }
        return 1.;
    }

    double vector_weight(unsigned sample) const noexcept {
        if (sample >= interpolation_) return 1.;
        if (cosine_) return 0.5 - 0.5 * std::cos(std::numbers::pi * sample / interpolation_);
        return static_cast<double>(sample) / (interpolation_ - 1);
    }

    Assignment assignment(BitReader& bits, bool absolute, Assignment prior) const {
        using namespace std::string_view_literals;
        const auto type = read(bits, 2);
        if (type == 0) {
            const auto id = read(bits, 10);
            // The 900-point index space is part of the bitstream even when
            // the build omits the direction coordinates.
            const auto limit = grid_.empty() ? 900u : grid_.size();
            if (id > limit) throw "invalid MPEG-H HOA direction index"sv;
            if (grid_.empty()) throw "unsupported MPEG-H HOA directional transport without nodes"sv;
            return {Kind::direction, id};
        }
        if (type == 1) {
            if (!vectors_) throw "unsupported MPEG-H HOA vector transport"sv;
            const bool entering = vector_mode_ == 1 && (absolute ? read(bits, 1) : prior.kind != Kind::vector);
            Quantizer q;
            const auto prefix = read(bits, 2);
            if (!prefix) {
                if (absolute || prior.kind != Kind::vector) throw "invalid MPEG-H HOA vector header reuse"sv;
                q = prior.quantizer;
            } else {
                q.bits = (prefix << 2) | read(bits, 2);
                if (q.bits == 4) {
#ifdef OOA_HAVE_MPEGH_HOA_CODEBOOK
                    q.book = read(bits, 3);
                    if (q.book >= 4 && q.book <= 6) throw "invalid MPEG-H HOA reserved codebook"sv;
                    if (!q.book && grid_.empty()) throw "unsupported MPEG-H HOA grid vectors without nodes"sv;
                    q.count = read(bits, count_bits_) + 1;
#else
                    throw "unsupported MPEG-H HOA vector codebook"sv;
#endif
                }
                if (q.bits >= 6) {
#ifdef OOA_HAVE_MPEGH_HOA_HUFFMAN
                    q.predict = !absolute && read(bits, 1);
                    q.by_order = read(bits, 1);
#else
                    throw "unsupported MPEG-H HOA Huffman vectors"sv;
#endif
                }
            }
            return {Kind::vector, 0, entering ? Transition::entering : Transition::continuing, q};
        }
        if (type == 3) return {};
        if (!additional_) throw "invalid MPEG-H HOA ambient assignment without coefficients"sv;

        // AddAmbHoaInfoChannel. A zero bit copies the preceding ACN.
        // A one signals release or, after a release, carries a new ACN.
        auto transition = Transition::entering;
        if (absolute) {
            const auto state = read(bits, 2);
            if (state == 3) throw "invalid MPEG-H HOA ambient transition state"sv;
            if (state == 0) transition = Transition::continuing;
            if (state == 2) transition = Transition::leaving;
        } else {
            const bool change = read(bits, 1);
            if (!change && prior.kind != Kind::ambient) throw "invalid MPEG-H HOA ambient continuation"sv;
            if (prior.kind == Kind::ambient && (!change || prior.transition != Transition::leaving))
                return {Kind::ambient, prior.index, change ? Transition::leaving : Transition::continuing};
        }
        const auto index = read(bits, ceil_log2(additional_));
        if (index >= additional_) throw "invalid MPEG-H HOA ambient index"sv;
        return {Kind::ambient, fixed_ + index, transition};
    }

    // Without a completed payload, prediction stays on its current column
    // and a vector starts and ends at its previous effective endpoint.
    void update(Slot& slot, Assignment next, const Row* weights) const noexcept {
        const auto prior = slot.current;
        slot.current = next;
        if (had_prediction_ || has_prediction_) {
            // A switch to a vector retains the old prediction on this
            // transport. Reassignment to an ambient or empty slot ends it.
            slot.previous_prediction = next.kind == Kind::direction || next.kind == Kind::vector
                ? slot.prediction : Row{};
            if (next.kind != Kind::direction) slot.prediction = {};
            else if (weights) slot.prediction = *weights;
        }
        slot.switched = (prior.kind == Kind::direction && next.kind == Kind::vector) ||
                        (prior.kind == Kind::vector && next.kind == Kind::direction);
        if (next.kind != Kind::direction && next.kind != Kind::vector) return;
        slot.from = slot.to;
        if (prior.kind == Kind::vector && vector_mode_ == 1) {
            // The previous frame faded these vector terms out completely.
            for (unsigned k = fixed_; k < channels_; ++k)
                if (ambient_state_[k] == Transition::entering) slot.from[k] = 0.;
        }
        if (next.kind == Kind::vector) {
            slot.to = weights ? *weights : slot.from;
            if (prior.kind == Kind::direction && !prior.index) slot.from = {};
            if (!slot.switched && prior.kind != Kind::vector) slot.from = slot.to;
            return;
        }
        // Direction zero can extend the previous direction for this AU
        // only. A vector transition always uses the actual direction ID.
        const auto previous = prior.kind == Kind::direction ? prior.index : 0u;
        if (next.index && next.index != previous) {
            slot.to = grid_column(next.index - 1);
        } else if (!previous) {
            slot.to = {};
        }
        if (!previous && !slot.switched) slot.from = slot.to;
    }

    // Evaluate each transport direction once, then mix the slots in ACN order.
    template<unsigned order, std::size_t N>
    static std::array<Row, N> make_matrix(const Direction (&directions)[N]) noexcept {
        static_assert(N == (order + 1) * (order + 1));
        std::array<Row, N> matrix{};
        for (unsigned ch = 0; ch < N; ++ch) {
            const auto values = column(order, directions[ch]);
            for (unsigned acn = 0; acn < N; ++acn) matrix[acn][ch] = values[acn];
        }
        return matrix;
    }

    // Fliege–Maier nodes in transport order, degrees left and up. Directions
    // recovered from the ambient encoder transform and checked against the
    // 9- and 16-node cubatures (docs/formats/mpegh-main.md). The transform
    // uses the directions alone, without the integration weights.
    static std::span<const Row> projection(unsigned order) noexcept {
        if (!order) return {};
        if (order == 1) {
            constexpr double a = std::numbers::sqrt2, b = std::numbers::sqrt3;
            static constexpr Row first[] = {
                {1., 1., 1., 1.}, {0., 0., a, -a}, {b, -1./b, -1./b, -1./b},
                {0., 2.*a/b, -a/b, -a/b}
            };
            return first;
        }
        if (order == 2) {
            static const auto second = make_matrix<2>({
                {0., 90.}, {0., -45.279536071},
                {-112.109473043, 20.810250719}, {112.109593254, 20.810247516},
                {-112.109457724, -48.379488099}, {-179.999948462, 0.559082182},
                {112.109577521, -48.379526946}, {39.369293228, 14.044832080},
                {-39.369126273, 14.044902095}
            });
            return second;
        }
        static const auto third = make_matrix<3>({
            {0., 90.}, {0., 41.063778501},
            {64.165956830, -26.423221582}, {-14.486210400, -59.261594235},
            {66.210227805, 28.199531452}, {116.910929442, -9.500334314},
            {-79.135828535, -26.423174203}, {15.509526797, -9.500351501},
            {-126.289796041, 0.109778216}, {131.623727980, 37.454804521},
            {-160.596133470, 37.454804465}, {172.515059222, -11.039711736},
            {123.467745101, -61.825361189}, {-36.399341386, 0.109765942},
            {-81.344563511, 35.341976131}, {-141.411287796, -50.840044538}
        });
        return third;
    }

    static unsigned ceil_log2(unsigned value) noexcept {
        return static_cast<unsigned>(std::bit_width(value - 1));
    }

    static unsigned read(BitReader& bits, unsigned width) {
        using namespace std::string_view_literals;
        std::uint64_t value;
        if (!bits.read(width, value)) throw "truncated MPEG-H HOA metadata"sv;
        return static_cast<unsigned>(value);
    }

    static void padding(BitReader& bits) {
        using namespace std::string_view_literals;
        if (bits.remaining_bits() >= 8 || read(bits, static_cast<unsigned>(bits.remaining_bits())))
            throw "invalid MPEG-H HOA metadata padding"sv;
    }
};

} // namespace ooa::mpegh
