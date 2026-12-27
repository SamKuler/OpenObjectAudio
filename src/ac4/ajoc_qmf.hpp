// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ajoc_decorr.hpp"
#include "ajoc_matrix.hpp"
#include "resampler.hpp"
#include <ooa/qmf.hpp>

#include <deque>
#include <optional>

namespace ooa::ac4 {

// One SIMPLE object segment. The QMF and FIR share input
// lookahead. Each nonempty result represents exactly one original AU.
class AjocQmf {
public:
    // Direct objects and adaptive Core bypass the upmix.
    explicit AjocQmf(std::optional<unsigned> fullband_upmix, bool lfe = false,
                     unsigned index = 13, unsigned inputs = 5);
    // Each analysis/synthesis bank owns the history of a single stream.
    AjocQmf(const AjocQmf&) = delete;
    AjocQmf& operator=(const AjocQmf&) = delete;
    AjocQmf(AjocQmf&&) = default;
    AjocQmf& operator=(AjocQmf&&) = default;

    [[nodiscard]] unsigned lookahead() const noexcept { return lookahead_; }
    [[nodiscard]] unsigned outputs() const noexcept { return static_cast<unsigned>(synthesis_.size()); }
    [[nodiscard]] unsigned pending_count() const noexcept { return static_cast<unsigned>(pending_.size()); }
    [[nodiscard]] std::vector<float> push(std::span<const float> interleaved, AjocFrame frame,
                                          FrameClock::Interval interval = {});
    // Supply the closing IMDCT overlap on the first call, then no input.
    [[nodiscard]] std::vector<float> finish(std::span<const float> tail = {});

private:
    struct WetSignal {
        AjocDecorr filter;
        std::array<std::complex<double>, 64> bands;
    };
    std::vector<QmfAnalysis> analysis_;
    std::vector<std::array<std::complex<double>, 64>> downmix_;
    std::vector<QmfSynthesis> synthesis_;
    std::vector<WetSignal> wet_;
    struct Pending {
        AjocFrame control;
        FrameClock::Interval interval;
    };
    std::deque<Pending> pending_;
    std::optional<Resampler> resampler_;
    unsigned samples_, preview_, history_, lookahead_, priming_;
    AjocMatrix current_, target_;
    unsigned remaining_{};
    std::vector<float> input_;
    std::vector<double> carry_;

    void advance(AjocFrame* frame, unsigned slot);
    std::vector<float> emit(std::span<const float> input);
};

} // namespace ooa::ac4
