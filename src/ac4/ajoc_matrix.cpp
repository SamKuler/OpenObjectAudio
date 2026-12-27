// SPDX-License-Identifier: Apache-2.0
#include "ajoc_matrix.hpp"
#include "../qmf_bands.hpp"
#include <ooa_ac4_ajoc.hpp>

#include <algorithm>
#include <cmath>
#include <string_view>

namespace ooa::ac4 {
namespace {
using namespace std::string_view_literals;

unsigned field(BitReader& bits, unsigned width = 1) {
    std::uint64_t value;
    if (!bits.read(width, value)) throw "truncated AC-4 A-JOC matrix"sv;
    return static_cast<unsigned>(value);
}

int symbol(BitReader& bits, unsigned book) {
    int node = static_cast<int>(ajoc::roots[book]);
    do {
        node = ajoc::tree[node][field(bits)];
    } while (node >= 0);
    return -1 - node;
}

struct Control {
    bool present{};
    unsigned bands{};
    bool coarse{};
    std::array<bool, max_ajoc_inputs + max_ajoc_decorr> columns{};
};

int wet_levels(bool coarse) { return coarse ? 21 : 41; }

// A disabled column must target zero. This also applies to targets
// inherited by a frame with no new data points, even during a ramp.
void check_disabled(const AjocState::Predictor& row, unsigned inputs, std::span<const bool> enabled) {
    for (unsigned d = 0; d < enabled.size(); ++d) {
        if (enabled[d]) continue;
        for (unsigned b = 0; b < row.bands; ++b)
            if (row.values[inputs + d][b] != wet_levels(row.coarse) / 2)
                throw "unsupported AC-4 A-JOC nonzero gain on disabled decorrelator"sv;
    }
}

// Part 2 §§5.7.3.2–3, Tables A.1–12. DF wraps within the quantizer.
// Pseudocode 16 predicts a quantized index at the same parameter-band
// ordinal. The current codebook supplies the signed delta and the current
// quantizer maps the result to a gain, even across a coarse/fine change.
void decode_row(BitReader& bits, std::span<const bool> enabled, const Control& control,
                bool frequency_only, unsigned history_columns, AjocState::Predictor& previous,
                AjocMatrix& matrix, unsigned o) {
    const auto inputs = matrix.dry.columns;
    const double step = control.coarse ? 205. / 1024 : 205. / 2048;
    const auto starts = band_starts(control.bands);
    for (unsigned ch = 0; ch < inputs + enabled.size(); ++ch) {
        const bool wet = ch >= inputs;
        const int levels = wet ? wet_levels(control.coarse) : (control.coarse ? 51 : 101);
        const unsigned book = (wet ? 6u : 0u) + !control.coarse;
        auto& q = previous.values[ch];
        if (!control.columns[ch]) {
            q.fill(static_cast<std::int16_t>(levels / 2));
            continue;
        }
        if (!frequency_only && field(bits)) {
            if (ch >= history_columns || control.bands > previous.bands)
                throw "unsupported AC-4 A-JOC time delta without matching predictor"sv;
            for (auto& index : std::span(q).first(control.bands)) {
                const auto next = index + symbol(bits, 4 + book) - (levels - 1);
                if (next < 0 || next >= levels) throw "invalid AC-4 A-JOC time delta"sv;
                index = static_cast<std::int16_t>(next);
            }
        } else {
            q[0] = static_cast<std::int16_t>(symbol(bits, book));
            for (unsigned b = 1; b < control.bands; ++b)
                q[b] = static_cast<std::int16_t>((q[b - 1] + symbol(bits, 2 + book)) % levels);
        }
        auto& gains = wet ? matrix.wet[ch - inputs][o] : matrix.dry[o][ch];
        for (unsigned b = 0; b < control.bands; ++b) {
            const int end = b + 1 < control.bands ? starts[b + 1] : 64;
            std::fill(gains.begin() + starts[b], gains.begin() + end, (q[b] - levels / 2) * step);
        }
    }
    previous.bands = control.bands;
    previous.coarse = control.coarse;
    check_disabled(previous, inputs, enabled);

    // Pseudocode 18: accumulate |wet|^T dry at each target, before
    // interpolation. Expand each object's own band grid onto the shared QMF grid.
    for (unsigned d = 0; d < enabled.size(); ++d) {
        const auto& wet = matrix.wet[d][o];
        for (unsigned ch = 0; ch < inputs; ++ch)
            for (unsigned sb = 0; sb < wet.size(); ++sb)
                matrix.pre[d][ch][sb] += std::abs(wet[sb]) * matrix.dry[o][ch][sb];
    }
}
} // namespace

AjocFrame read_ajoc_matrix(BitReader& bits, unsigned upmix, AjocState& state, bool allow_wet,
                           unsigned slots, unsigned inputs) {
    AjocFrame frame;
    frame.decorrelators = field(bits, 3);
    if (frame.decorrelators && !allow_wet) throw "unsupported AC-4 A-JOC decorrelators"sv;
    std::array<bool, max_ajoc_decorr> mask{};
    auto enabled = std::span(mask).first(frame.decorrelators);
    for (auto& active : enabled) active = field(bits);
    std::vector<Control> controls(upmix);
    for (auto& c : controls) c.present = field(bits);
    const auto count = field(bits, 2);
    if (count > 2) throw "invalid AC-4 A-JOC data point count"sv;
    frame.points.resize(count);
    for (unsigned i = 0; i < count; ++i) {
        auto& point = frame.points[i];
        point.start = field(bits, 5);
        point.length = field(bits, 6) + 1;
        if (point.start >= slots || (i && point.start <= frame.points[i - 1].start))
            throw "invalid AC-4 A-JOC data point position"sv;
        point.matrix.dry.resize(upmix, inputs);
        point.matrix.resize_decorrelators(frame.decorrelators);
    }

    for (auto& c : controls) {
        if (!count || !c.present) continue;
        constexpr unsigned bands[]{23, 15, 12, 9, 7, 5, 3, 1};
        c.bands = bands[field(bits, 3)];
        c.coarse = field(bits);
        const bool sparse = field(bits);
        for (unsigned ch = 0; ch < inputs; ++ch) c.columns[ch] = !sparse || field(bits);
        // §6.2.5.3 sends every wet column in dense mode. Only sparse
        // masks omit the bits for disabled decorrelators.
        for (unsigned d = 0; d < enabled.size(); ++d)
            c.columns[inputs + d] = !sparse || (enabled[d] && field(bits));
    }

    // §6.2.5.3 carries this bit even with no new data points.
    const bool no_dt = field(bits);
    if (!count) {
        if (frame.decorrelators > state.decorrelators)
            throw "unsupported AC-4 A-JOC new decorrelator without target"sv;
        if (!std::ranges::equal(controls, state.previous, [](const auto& c, const auto& previous) {
                return c.present == (previous.bands != 0);
            }))
            throw "unsupported AC-4 A-JOC continuation without matching controls"sv;
        for (const auto& row : state.previous) check_disabled(row, inputs, enabled);
        state.decorrelators = frame.decorrelators;
        return frame;
    }
    auto next = state.previous;
    if (next.size() != upmix) next.assign(upmix, {});
    for (unsigned o = 0; o < upmix; ++o) {
        const auto& c = controls[o];
        if (!c.present) {
            next[o] = {}; // Inactive targets have zero gain on every input.
        } else {
            // §5.7.3.2 predicts by index. A new wet column needs an
            // absolute or omitted first target before it can use DT.
            for (unsigned dp = 0; dp < count; ++dp) {
                const auto history = inputs + (dp ? frame.decorrelators : state.decorrelators);
                decode_row(bits, enabled, c, !dp && no_dt, history, next[o], frame.points[dp].matrix, o);
            }
        }
    }
    state.decorrelators = frame.decorrelators;
    state.previous = std::move(next);
    return frame;
}

} // namespace ooa::ac4
