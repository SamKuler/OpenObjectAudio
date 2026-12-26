// SPDX-License-Identifier: Apache-2.0
#include "ooa/joc_signal_decoder.hpp"
#include "ooa/qmf.hpp"
#include "joc_phase.hpp"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <limits>

namespace ooa {
namespace {

using Status = JocSignalStatus;
using Boundary = JocSignalBoundary;
constexpr std::size_t hop = std::tuple_size_v<JocQmfSlot>;
constexpr std::size_t max_channels = 7;
constexpr std::size_t max_rows = 16;
static_assert(JocReconstructor::frame_slots * hop == JocSignalDecoder::frame_samples);
// After its final input slot each §7 filter can contribute nine further slots.
static_assert(2 * (640 / hop - 1) * hop == JocSignalDecoder::tail_samples);

using SignalProfile = JocSignalFormat;
constexpr std::uint32_t phase_delay = detail::JocPhase::center * hop;
constexpr JocSignalTiming phase_timing{JocSignalTiming{}.delay_samples + phase_delay,
                                       JocSignalTiming{}.tail_samples + 2 * phase_delay};

constexpr SignalProfile profile_for(unsigned config, std::uint32_t rate) {
    if (config < 3) return {JocSignalProfile::unshifted, {}};
    return {rate == 48000 ? JocSignalProfile::ooa_phase_48k_v1 : JocSignalProfile::ooa_phase_hz_v1, phase_timing};
}

struct BasePlanes {
    std::array<std::span<const float>, max_channels> channels{};
    std::span<const float> lfe;
};

std::optional<BasePlanes> base_planes(const SceneFrame& frame, unsigned config,
                                      unsigned channels) {
    const auto& data = frame.data();
    if (data.elements.size() != 1) return std::nullopt;
    const auto* bed = std::get_if<DirectSpeakers>(&data.elements[0].content);
    if (!bed) return std::nullopt;

    // TS 103 420 Table 47 names the native matrix columns; LFE bypasses the matrix.
    using Role = SpeakerRole;
    std::array roles{Role::front_left, Role::front_right, Role::centre, Role::surround_left,
                     Role::surround_right, Role::rear_left, Role::rear_right};
    if (config == 2 || config == 4) {
        roles[5] = Role::top_front_left;
        roles[6] = Role::top_front_right;
    }
    const auto expected = std::span(roles).first(channels);
    BasePlanes planes;
    for (std::size_t i = 0; i < bed->signals.size(); ++i) {
        const auto id = bed->signals[i];
        const auto previous = std::span(bed->signals).first(i);
        if (std::ranges::find(previous, id) != previous.end()) return std::nullopt;
        const auto& samples = frame.plane(id)->samples; // Validated by SceneFrame.
        const auto role = bed->layout[i].role;
        if (role == Role::lfe) {
            planes.lfe = samples;
        } else {
            const auto ch = std::ranges::find(expected, role);
            if (ch == expected.end()) return std::nullopt;
            planes.channels[ch - expected.begin()] = samples;
        }
    }
    for (auto plane : std::span(planes.channels).first(channels))
        if (plane.empty()) return std::nullopt;
    return planes;
}

struct Continuity {
    std::uint64_t epoch{};
    std::uint32_t rate{};
    std::int64_t next_input{};
    unsigned sequence{}, config{};
    std::size_t rows{};
    bool lfe{};
};

struct ClipGainRamp {
    double start{}, target{};

    double at(std::size_t n) const noexcept {
        constexpr std::size_t duration = 256;
        if (n >= duration) return target;
        return start + (target - start) * (static_cast<double>(n) / duration);
    }
};

Boundary boundary_for(const std::optional<Continuity>& last, const JocDecodedFrame& joc,
                      const FrameInfo& base, bool lfe) {
    if (!last) return Boundary::stream_start;
    if (last->rate != base.sample_rate || last->config != joc.downmix_config ||
        last->rows != joc.objects.size() || last->lfe != lfe)
        return Boundary::configuration_change;
    if (joc.reset_history || last->epoch != base.epoch || last->next_input != base.start_sample ||
        joc.sequence_count != last->sequence % 1023 + 1)
        return Boundary::discontinuity;
    return Boundary::continuous;
}

template<class Bank>
std::vector<Bank> make_banks(std::size_t count, std::span<const float, 640> window) {
    std::vector<Bank> banks;
    banks.reserve(count);
    for (std::size_t i = 0; i < count; ++i) banks.emplace_back(window);
    return banks;
}

Status validate_profile(const JocDecodedFrame& joc, std::uint32_t rate) {
    constexpr std::array<unsigned, 5> counts{5, 7, 7, 5, 7}; // Table 48.
    if (joc.downmix_config >= counts.size() || joc.channels != counts[joc.downmix_config] ||
        joc.objects.empty() || joc.objects.size() > max_rows || joc.sequence_count > 1023 ||
        joc.clip_gain_x > 7 || joc.clip_gain_y > 31)
        return Status::invalid_parameters;
    const double printed = 1.0 + std::ldexp(joc.clip_gain_y / 32.0,
                                           static_cast<int>(joc.clip_gain_x) - 4);
    if (joc.clip_gain != printed) return Status::invalid_parameters;
    if (!joc_signal_format(joc.downmix_config, rate))
        return Status::unsupported_phase_shift;
    return Status::ok;
}

Status prepare_input(const JocDecodedFrame& joc, const SceneFrame& base, std::optional<BasePlanes>& source,
                     std::array<JocObjectMatrix, max_rows>& rows) {
    const auto& info = base.data().info;
    if (auto status = validate_profile(joc, info.sample_rate); status != Status::ok) return status;
    const auto profile = profile_for(joc.downmix_config, info.sample_rate);
    if (info.sample_count != JocSignalDecoder::frame_samples ||
        info.start_sample < std::numeric_limits<std::int64_t>::min() + profile.timing.delay_samples ||
        info.start_sample > std::numeric_limits<std::int64_t>::max() -
                            (JocSignalDecoder::frame_samples + profile.timing.tail_samples - profile.timing.delay_samples))
        return Status::invalid_interval;
    source = base_planes(base, joc.downmix_config, joc.channels);
    if (!source) return Status::incompatible_base_layout;

    const auto count = joc.objects.size();
    for (std::size_t i = 0; i < count; ++i) {
        auto row = joc.objects[i].matrix();
        if (!row) return Status::missing_matrix;
        rows[i] = *row;
    }

    return Status::ok;
}

} // namespace

std::optional<JocSignalFormat> joc_signal_format(unsigned config, std::uint32_t rate) noexcept {
    if (config > 4 || (config >= 3 && !detail::JocPhase::coefficients(rate))) return {};
    return profile_for(config, rate);
}

std::optional<JocSignalFormat> joc_signal_format(unsigned config) noexcept {
    return joc_signal_format(config, 48000);
}

struct JocSignalBlock::Planes {
    Planes(std::size_t row_count, std::size_t samples, bool with_lfe)
        : rows(row_count), lfe(with_lfe ? samples : 0) {
        for (auto& row : rows) row.resize(samples);
    }
    std::vector<std::vector<float>> rows;
    std::vector<float> lfe;
};

std::size_t JocSignalBlock::row_count() const noexcept { return planes_ ? planes_->rows.size() : 0; }

std::span<const float> JocSignalBlock::row(std::size_t index) const noexcept {
    return std::span(planes_->rows[index]).subspan(offset_, info_.sample_count);
}

std::span<const float> JocSignalBlock::lfe() const noexcept {
    if (!planes_ || planes_->lfe.empty()) return {};
    return std::span(planes_->lfe).subspan(offset_, info_.sample_count);
}

struct JocSignalDecoder::State {
    State(std::span<const float, 640> prototype, JocSignalOptions options)
        : interpretation(options.clip_gain_interpretation) {
        std::ranges::copy(prototype, window.begin());
    }

    std::array<float, 640> window;
    const JocClipGainInterpretation interpretation;
    ClipGainRamp gain;
    std::vector<QmfAnalysis> analysis;
    std::vector<QmfSynthesis> synthesis;
    std::optional<detail::JocPhase> phase;
    JocReconstructor matrix;
    // Each coded endpoint uses at most seven columns × 23 bands (Tables 48, 50).
    std::array<std::array<std::uint8_t, max_channels * 23>, max_rows> end_coefficients;
    std::array<JocObjectMatrix, max_rows> endpoints; // Views into end_coefficients.
    std::array<float, phase_timing.delay_samples> lfe_history{};
    std::optional<Continuity> last;
    JocSignalBlock pending;
    bool closed{}, failed{};

    bool reconstruct(const BasePlanes& source, JocSignalBlock::Planes& target,
                     const JocSignalTiming& timing, bool tail) {
        std::array<JocQmfSlot, max_channels> x;
        std::array<JocQmfSlot, max_rows> z;
        std::array<double, hop> pcm;
        std::array<double, hop> scales;
        const auto samples = target.rows.front().size();
        for (std::size_t n = 0; n < samples; n += hop) {
            if (!tail) {
                for (std::size_t i = 0; i < hop; ++i) scales[i] = gain.at(n + i);
            } else if (n % frame_samples == 0) {
                // Hold the final declared point even for steep offsets beyond
                // slot 23. The reconstructor consumes up to one frame per begin.
                const auto status = matrix.begin_frame(analysis.size(),
                    std::span(endpoints).first(synthesis.size()), 1);
                assert(status == JocReconstructionStatus::ok);
                (void)status;
            }
            for (std::size_t ch = 0; ch < analysis.size(); ++ch) {
                if (tail) pcm.fill(0);
                else {
                    for (std::size_t i = 0; i < hop; ++i)
                        pcm[i] = source.channels[ch][n + i] * scales[i];
                }
                analysis[ch].process(pcm, x[ch]);
            }
            auto input = std::span(x).first(analysis.size());
            if (phase) phase->process(input);
            const auto status = matrix.process(input, std::span(z).first(synthesis.size()));
            assert(status == JocReconstructionStatus::ok);
            (void)status;
            for (std::size_t obj = 0; obj < synthesis.size(); ++obj) {
                synthesis[obj].process(z[obj], pcm);
                for (std::size_t i = 0; i < hop; ++i) {
                    if (!(std::abs(pcm[i]) <= std::numeric_limits<float>::max())) return false;
                    target.rows[obj][n + i] = static_cast<float>(pcm[i]);
                }
            }
        }
        if (!target.lfe.empty()) {
            auto dst = std::ranges::copy(std::span(lfe_history).first(timing.delay_samples),
                                         target.lfe.begin()).out;
            if (!tail) {
                const std::size_t history_start = frame_samples - timing.delay_samples;
                for (std::size_t n = 0; n < frame_samples; ++n) {
                    const double sample = source.lfe[n] * gain.at(n);
                    if (std::abs(sample) > std::numeric_limits<float>::max()) return false;
                    const auto restored = static_cast<float>(sample);
                    if (n < history_start) dst[n] = restored;
                    else lfe_history[n - history_start] = restored;
                }
            }
        }
        return true;
    }

    Status enqueue(const BasePlanes& source, std::shared_ptr<JocSignalBlock::Planes> pcm,
                   std::int64_t input_start, Boundary boundary, bool tail) {
        const auto profile = profile_for(last->config, last->rate);
        if (!reconstruct(source, *pcm, profile.timing, tail)) {
            failed = true;
            return Status::numerical_failure;
        }
        pending.info_.epoch = last->epoch;
        pending.info_.sample_rate = last->rate;
        pending.info_.start_sample = input_start - profile.timing.delay_samples;
        pending.info_.sample_count = tail ? profile.timing.tail_samples : frame_samples;
        pending.info_.filter_tail = tail;
        pending.info_.boundary = boundary;
        pending.info_.profile = profile.name;
        pending.info_.timing = profile.timing;
        pending.info_.clip_gain = tail ? std::nullopt :
            std::optional{JocSignalInfo::ClipRamp{gain.start, gain.target}};
        pending.planes_ = std::move(pcm);
        return Status::ok;
    }

    Status drain_tail() {
        auto pcm = std::make_shared<JocSignalBlock::Planes>(
            last->rows, profile_for(last->config, last->rate).timing.tail_samples, last->lfe);
        auto result = enqueue({}, std::move(pcm), last->next_input, Boundary::continuous, true);
        last.reset();
        return result;
    }
};

JocSignalDecoder::JocSignalDecoder(std::span<const float, 640> window, JocSignalOptions options)
    : state_(std::make_unique<State>(window, options)) {}
JocSignalDecoder::~JocSignalDecoder() = default;

Status JocSignalDecoder::check_input(const JocDecodedFrame& joc, const SceneFrame& base) {
    std::optional<BasePlanes> source;
    std::array<JocObjectMatrix, max_rows> rows;
    return prepare_input(joc, base, source, rows);
}

Status JocSignalDecoder::submit(const JocDecodedFrame& joc, const SceneFrame& base) {
    auto& st = *state_;
    if (st.failed) return Status::numerical_failure;
    if (st.closed) return Status::input_closed;
    if (st.pending.info_.sample_count) return Status::need_output;
    std::optional<BasePlanes> source;
    std::array<JocObjectMatrix, max_rows> rows;
    if (const auto status = prepare_input(joc, base, source, rows); status != Status::ok) return status;
    const auto count = joc.objects.size();
    const auto& info = base.data().info;
    const auto profile = profile_for(joc.downmix_config, info.sample_rate);
    const bool has_lfe = !source->lfe.empty();
    const auto boundary = boundary_for(st.last, joc, info, has_lfe);
    auto pcm = std::make_shared<JocSignalBlock::Planes>(count, frame_samples, has_lfe);
    auto analysis = st.analysis.size() == joc.channels ? std::vector<QmfAnalysis>{} :
                    make_banks<QmfAnalysis>(joc.channels, st.window);
    auto synthesis = st.synthesis.size() == count ? std::vector<QmfSynthesis>{} :
                     make_banks<QmfSynthesis>(count, st.window);
    std::optional<detail::JocPhase> fresh_phase;
    if (boundary != Boundary::continuous && profile.name != JocSignalProfile::unshifted)
        fresh_phase.emplace(joc.channels, *detail::JocPhase::coefficients(info.sample_rate));

    JocReconstructor fresh;
    auto& next = boundary == Boundary::continuous ? st.matrix : fresh;
    if (next.begin_frame(joc.channels, std::span(rows).first(count), 1.0) !=
        JocReconstructionStatus::ok) return Status::invalid_parameters;

    for (std::size_t i = 0; i < count; ++i) {
        const auto& row = rows[i];
        const auto final_point = row.coefficients.last(joc.channels * row.band_count);
        auto saved = std::span(st.end_coefficients[i]).first(final_point.size());
        std::ranges::copy(final_point, saved.begin());
        st.endpoints[i] = {row.band_count, row.quantization_steps, 1, JocSlope::smooth, {}, saved};
    }

    if (boundary != Boundary::continuous) {
        st.matrix = std::move(fresh);
        st.phase = std::move(fresh_phase);
        if (analysis.empty()) {
            for (auto& bank : st.analysis) bank.reset();
        } else {
            st.analysis = std::move(analysis);
        }
        if (synthesis.empty()) {
            for (auto& bank : st.synthesis) bank.reset();
        } else {
            st.synthesis = std::move(synthesis);
        }
        st.lfe_history.fill(0);
    }
    const double scale = st.interpretation == JocClipGainInterpretation::encoded_downmix
        ? std::ldexp(1.0 + joc.clip_gain_y / 32.0, static_cast<int>(joc.clip_gain_x) - 4)
        : joc.clip_gain;
    st.gain = {boundary == Boundary::continuous ? st.gain.target : scale, scale};
    st.last = Continuity{info.epoch, info.sample_rate, info.start_sample + frame_samples,
                         joc.sequence_count, joc.downmix_config, count, has_lfe};
    return st.enqueue(*source, std::move(pcm), info.start_sample, boundary, false);
}

JocSignalResult JocSignalDecoder::receive(std::size_t max_samples) {
    auto& st = *state_;
    if (st.failed) return {Status::numerical_failure, {}};
    if (max_samples == 0) return {Status::invalid_chunk_size, {}};
    if (!st.pending.info_.sample_count) {
        if (!st.closed) return {Status::need_input, {}};
        if (!st.last) return {Status::end_of_stream, {}};
        if (auto status = st.drain_tail(); status != Status::ok) return {status, {}};
    }
    auto block = st.pending;
    block.info_.sample_count = static_cast<std::uint32_t>(
        std::min<std::size_t>(block.info_.sample_count, max_samples));
    st.pending.info_.sample_count -= block.info_.sample_count;
    if (st.pending.info_.sample_count) {
        st.pending.info_.start_sample += block.info_.sample_count;
        st.pending.offset_ += block.info_.sample_count;
        st.pending.info_.boundary = Boundary::continuous;
    } else {
        st.pending = {};
    }
    return {Status::ok, std::move(block)};
}

void JocSignalDecoder::finish() noexcept { state_->closed = true; }
void JocSignalDecoder::reset() noexcept {
    state_->pending = {};
    state_->last.reset();
    state_->closed = false;
    state_->failed = false;
}

} // namespace ooa
