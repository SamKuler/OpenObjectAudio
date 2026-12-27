// SPDX-License-Identifier: Apache-2.0
// Head-related responses from outside liboar, as spherical-harmonic ear
// filters for the scene binaural renderer. Measured responses are fitted by
// fit_external_filters(); load_sofa_hrtf() (sofa_hrtf.hpp) reads them from an
// AES69 SimpleFreeFieldHRIR file. See docs/rendering.md#外部-hrtf.
#pragma once

#include "ooa/binaural_filters.hpp"
#include "sh_binaural.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace ooa {

enum class HrtfError {
    none,
    invalid_name,            // Empty, or longer than 64 bytes.
    unavailable,             // Built without the SOFA reader.
    invalid_file,            // The SOFA reader refused the file.
    unsupported_conventions, // Not SOFA SimpleFreeFieldHRIR with FIR data.
    unsupported_sample_rate, // The fitter requires one clock at 48 or 96 kHz.
    unsupported_receivers,   // Not two cartesian ears, left and right.
    unsupported_orientation, // A listener view or up other than SOFA's x front, z up.
    unsupported_delay,       // Nonzero Data.Delay.
    unsupported_length,      // Fewer than 16 or more than 2048 samples.
    too_few_measurements,    // Fewer than 16.
    too_many_measurements,   // More than 16384.
    invalid_values,          // A direction or sample that is not finite, or a silent response.
    insufficient_coverage,   // The directions do not determine order-3 components.
};

// Where a set came from; text fields are the file's own attributes.
struct HrtfProvenance {
    std::string sha256; // Of the file the set was read from.
    std::string conventions, title, database, listener, organization, license, references;
};

// An immutable set: the selectable name and description (a
// BinauralFilterSet whose iamf_profile is no_iamf_profile), the ear filters
// and how they were derived. The renderers that select it share it.
class ExternalBinauralFilters {
public:
    static constexpr std::uint32_t min_length = 16, max_length = 2048;
    static constexpr std::uint32_t min_measurements = 16, max_measurements = 16384;
    static constexpr std::uint32_t no_iamf_profile = std::numeric_limits<std::uint32_t>::max();
    // Precomputed banks carry their native FIR clock. The renderer checks
    // that the selected bank matches the input, including after a switch.
    ExternalBinauralFilters(std::string name, detail::ShFilterBank bank, HrtfProvenance provenance,
                            std::uint32_t onset, double gain, std::uint32_t measurements,
                            std::uint32_t sample_rate = 48000);
    ExternalBinauralFilters(const ExternalBinauralFilters&) = delete;
    ExternalBinauralFilters& operator=(const ExternalBinauralFilters&) = delete;

    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] static constexpr bool supports_rate(double hz) noexcept { return hz == 48000 || hz == 96000; }

    [[nodiscard]] static bool valid_size(std::size_t length, std::size_t values) noexcept {
        return length >= min_length && length <= max_length && values == detail::sh_components * length;
    }
    // Shared by the scene renderer and IAMF's precomputed filter input.
    [[nodiscard]] static bool valid_bank(std::size_t length, std::span<const float> left,
                                         std::span<const float> right) noexcept {
        if (!valid_size(length, left.size()) || right.size() != left.size()) return false;
        const auto finite = [](float x) { return std::isfinite(x); };
        return std::ranges::all_of(left, finite) && std::ranges::all_of(right, finite);
    }
    [[nodiscard]] const BinauralFilterSet& set() const noexcept { return set_; }
    [[nodiscard]] const detail::ShFilterBank& bank() const noexcept { return bank_; }
    [[nodiscard]] const HrtfProvenance& provenance() const noexcept { return provenance_; }
    // The earliest sample at which any measured response reaches a tenth of
    // its peak (−20 dB); the fit aligns all responses there.
    [[nodiscard]] std::uint32_t onset() const noexcept { return onset_; }
    // The factor applied to the fitted filters for unit diffuse-field energy.
    [[nodiscard]] double gain() const noexcept { return gain_; }
    [[nodiscard]] std::uint32_t measurements() const noexcept { return measurements_; }

private:
    std::string name_, description_, source_;
    detail::ShFilterBank bank_;
    HrtfProvenance provenance_;
    std::uint32_t onset_, measurements_;
    double gain_;
    BinauralFilterSet set_;
};

struct HrtfMeasurement {
    double azimuth{}, elevation{}; // Degrees, to the left and up; azimuth 0 is in front.
    std::span<const float> left, right;
};

struct ExternalFiltersResult {
    HrtfError error{};
    std::shared_ptr<const ExternalBinauralFilters> filters;
};

// Order-3 ear filters of `length` samples (the measured length) from far-field
// measurements at 48 or 96 kHz, preserving their sample rate. The common
// onset is removed before fitting. Below 2 kHz the components are a weighted
// least-squares fit of the complex responses. At 2 kHz and above the fit
// matches magnitudes and takes each
// direction's phase from the fit one frequency bin lower (MagLS). Each
// direction weighs the inverse of the number of measurements within 10
// degrees of it. The fit is then delayed by the onset again and scaled to unit
// diffuse-field energy per ear, the mean of the two ears: a source of unit
// energy from a uniformly random direction leaves each ear with unit energy on
// average. Allocates; run it outside the audio thread.
[[nodiscard]] ExternalFiltersResult fit_external_filters(std::string name, std::uint32_t sample_rate,
                                                         std::uint32_t length,
                                                         std::span<const HrtfMeasurement> measurements,
                                                         HrtfProvenance provenance);

} // namespace ooa
