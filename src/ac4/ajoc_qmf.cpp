// SPDX-License-Identifier: Apache-2.0
#include "ajoc_qmf.hpp"
#include "frame_clock.hpp"
#include "pcm.hpp"
#include <ooa_ac4_ajoc.hpp>

#include <algorithm>
#include <utility>

namespace ooa::ac4 {
namespace {
constexpr unsigned hop = 64;
using Bands = std::array<std::complex<double>, hop>;

Bands apply_row(std::span<const AjocGains> row, std::span<const Bands> downmix) {
    Bands result{};
    for (unsigned ch = 0; ch < row.size(); ++ch)
        for (unsigned sb = 0; sb < hop; ++sb)
            result[sb] += row[ch][sb] * downmix[ch][sb];
    return result;
}

// TS 103 190-1 Table 188, in frame_rate_index order. SIMPLE mode
// retains six QMF slots (§5.7.1), independent of the transform length.
struct Alignment { unsigned pcm, controls; };
constexpr Alignment alignment[]{
    {288,1}, {288,1}, {352,1}, {96,1}, {96,1}, {960,2}, {960,2},
    {1056,2}, {672,2}, {672,2}, {1312,4}, {864,4}, {864,4}, {352,1}
};
static_assert(std::size(alignment) == frame_lengths.size());
} // namespace

AjocQmf::AjocQmf(std::optional<unsigned> fullband_upmix, bool lfe, unsigned index, unsigned inputs)
    : downmix_(inputs + lfe), samples_(internal_samples(index)) {
    const auto [pcm, controls] = alignment[index];
    // The first controlled hop starts at origin in the IMDCT stream.
    // Remove the bank pair's 577-sample peak delay relative to half a
    // transform. Process enough whole hops to supply the FIR's right wing.
    const auto origin = controls * samples_ - pcm - 6 * hop;
    const auto trim = samples_ / 2 + 577 - origin;
    const auto right = index == 13 ? 0 : Resampler::radius;
    preview_ = (trim + right + hop - 1) / hop;
    const auto ahead = origin + preview_ * hop;
    lookahead_ = priming_ = (ahead + samples_ - 1) / samples_;
    history_ = lookahead_ * samples_ - ahead;
    const auto outputs = fullband_upmix.value_or(inputs) + lfe;
    if (right) resampler_.emplace(index, outputs);
    analysis_.reserve(inputs + lfe);
    synthesis_.reserve(outputs);
    for (unsigned ch = 0; ch < inputs + lfe; ++ch) analysis_.emplace_back(ajoc::qwin);
    for (unsigned o = 0; o < outputs; ++o) synthesis_.emplace_back(ajoc::qwin);
    current_.dry.resize(fullband_upmix.value_or(0), inputs);
    input_.resize((history_ + samples_) * analysis_.size());
    carry_.resize((preview_ * hop - trim) * synthesis_.size());
}

void AjocQmf::advance(AjocFrame* frame, unsigned slot) {
    if (frame) {
        // §5.7.3.6.1 uses this frame's count from its first QMF slot.
        // Keep the shared indices and their unfinished ramps. New ones
        // start with zero gains and fresh filters.
        if (slot == 0 && frame->decorrelators != wet_.size()) {
            wet_.resize(frame->decorrelators);
            current_.resize_decorrelators(frame->decorrelators);
            if (remaining_) target_.resize_decorrelators(frame->decorrelators);
        }
        // §6.3.6.4.2 counts start_pos as the first participating slot.
        // Retarget from the last applied value, even during a ramp.
        for (auto& point : frame->points) {
            if (point.start != slot) continue;
            target_ = std::move(point.matrix);
            remaining_ = point.length;
        }
    }
    if (!remaining_) return;
    if (remaining_ == 1) {
        current_ = std::move(target_);
    } else {
        const auto ramp = [&](std::span<AjocGains> gains, std::span<const AjocGains> target) {
            for (std::size_t i = 0; i < gains.size(); ++i)
                for (unsigned sb = 0; sb < hop; ++sb)
                    gains[i][sb] += (target[i][sb] - gains[i][sb]) / remaining_;
        };
        ramp(current_.dry.gains, target_.dry.gains);
        ramp(current_.pre.gains, target_.pre.gains);
        ramp(current_.wet.gains, target_.wet.gains);
    }
    --remaining_;
}

std::vector<float> AjocQmf::emit(std::span<const float> input) {
    const auto inputs = analysis_.size();
    const bool lfe = inputs > current_.dry.columns;
    const auto objects = synthesis_.size();
    const auto carry = carry_.size() / objects;
    const auto slots = samples_ / hop;
    std::vector<float> output(priming_ ? 0 : samples_ * objects);
    const auto checked = [](double x) { return pcm_sample(x, PcmOverflow::filter); };
    if (!priming_) std::ranges::transform(carry_, output.begin(), checked);
    auto current = input_.begin() + history_ * inputs;
    if (input.empty()) std::fill(current, input_.end(), 0.f);
    else std::ranges::copy(input, current);
    std::array<double, hop> pcm;
    for (unsigned i = 0; i < slots; ++i) {
        for (unsigned ch = 0; ch < inputs; ++ch) {
            for (unsigned n = 0; n < hop; ++n) pcm[n] = input_[(i * hop + n) * inputs + ch];
            analysis_[ch].process(pcm, downmix_[ch]);
        }
        // At 120 fps the preview alone spans more than a whole AU.
        // Before the first control only analysis runs; after the last
        // control an unfinished ramp continues through the closing overlap.
        const auto slot = i + preview_;
        if (slot / slots < priming_) continue;

        const auto synthesize = [&](unsigned o, const Bands& bands) {
            synthesis_[o].process(bands, pcm);
            for (unsigned n = 0; n < hop; ++n) {
                const auto position = carry + i * hop + n;
                if (position >= samples_)
                    carry_[(position - samples_) * objects + o] = pcm[n];
                else if (!priming_)
                    output[position * objects + o] = pcm_sample(pcm[n], PcmOverflow::filter);
            }
        };
        // §5.7.2.3 inserts LFE after any reconstructed L/R/C in Q′out.
        // The host uses §6.2.3.4 OAMD order instead: take LFE straight
        // from the final analysis plane to slot 0 and preserve Qout rows.
        if (lfe) synthesize(0, downmix_.back());
        // §§4.8.3.9, 4.8.7. Direct objects and adaptive Core
        // share the Full clock and bypass all matrix processing.
        if (!current_.dry.rows) {
            for (unsigned ch = 0; ch < current_.dry.columns; ++ch) synthesize(ch + lfe, downmix_[ch]);
            continue;
        }
        const auto frame = slot / slots - priming_;
        advance(frame < pending_.size() ? &pending_[frame].control : nullptr, slot % slots);

        // Part 2 §5.7.3.6, pseudocode 18. Every index keeps filtering
        // across changes of the sparse mask, including zero-input slots.
        for (unsigned d = 0; d < wet_.size(); ++d) {
            auto& signal = wet_[d];
            signal.bands = apply_row(current_.pre[d], downmix_);
            signal.filter.process(d, signal.bands);
        }
        for (unsigned o = 0; o < current_.dry.rows; ++o) {
            auto mixed = apply_row(current_.dry[o], downmix_);
            for (unsigned d = 0; d < wet_.size(); ++d) {
                const auto& gains = current_.wet[d][o];
                for (unsigned sb = 0; sb < hop; ++sb)
                    mixed[sb] += gains[sb] * wet_[d].bands[sb];
            }
            synthesize(o + lfe, mixed);
        }
    }
    std::copy(input_.begin() + samples_ * inputs, input_.end(), input_.begin());
    if (priming_) {
        --priming_;
        return {};
    }
    const auto interval = pending_.front().interval;
    pending_.pop_front();
    if (!resampler_) return output;
    // The right wing is silence at a splice or EOS, even if the QMF
    // filter tail itself continues beyond the final programme sample.
    const auto end = output.size();
    if (!pending_.empty()) {
        output.resize(end + Resampler::radius * objects);
        std::transform(carry_.begin(), carry_.begin() + Resampler::radius * objects,
                       output.begin() + end, checked);
    }
    const std::span<const float> all(output);
    return resampler_->convert(all.first(end), interval, all.subspan(end));
}

std::vector<float> AjocQmf::push(std::span<const float> input, AjocFrame frame, FrameClock::Interval interval) {
    pending_.push_back({std::move(frame), interval});
    return emit(input);
}

std::vector<float> AjocQmf::finish(std::span<const float> tail) {
    if (pending_.empty()) return {};
    while (priming_) {
        (void)emit(tail);
        tail = {};
    }
    return emit(tail);
}

} // namespace ooa::ac4
