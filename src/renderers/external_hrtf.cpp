// SPDX-License-Identifier: Apache-2.0
#include "external_hrtf.hpp"

#include <boost/numeric/ublas/lu.hpp>
#include <ear/fft.hpp>

#include <algorithm>
#include <bit>
#include <cmath>
#include <complex>
#include <limits>
#include <numbers>

namespace ooa {
namespace {

constexpr double magnitude_from_hz = 2000, density_radius_degrees = 10;
constexpr std::size_t components = detail::sh_components;

using Complex = std::complex<double>;

namespace ublas = boost::numeric::ublas;

std::string describe(const HrtfProvenance& p, std::size_t measurements) {
    std::string text = p.conventions.empty() ? "HRIR" : p.conventions;
    for (const auto* part : {&p.title, &p.database, &p.listener})
        if (!part->empty()) text += ", " + *part;
    if (!measurements) return text + ", precomputed order-3 filters";
    return text + ", " + std::to_string(measurements) + " directions, order-3 MagLS fit";
}

} // namespace

ExternalBinauralFilters::ExternalBinauralFilters(std::string name, detail::ShFilterBank bank,
                                                 HrtfProvenance provenance, std::uint32_t onset, double gain,
                                                 std::uint32_t measurements, std::uint32_t sample_rate)
    : name_(std::move(name)), description_(describe(provenance, measurements)),
      source_(provenance.organization.empty() ? provenance.database : provenance.organization),
      bank_(std::move(bank)), provenance_(std::move(provenance)), onset_(onset), measurements_(measurements),
      gain_(gain), set_{name_, description_, source_, provenance_.sha256, sample_rate, bank_.length,
                        detail::sh_order, no_iamf_profile} {}

bool ExternalBinauralFilters::valid() const noexcept {
    return !name_.empty() && name_.size() <= 64 && valid_bank(bank_.length, bank_.left, bank_.right);
}

ExternalFiltersResult fit_external_filters(std::string name, std::uint32_t sample_rate, std::uint32_t length,
                                           std::span<const HrtfMeasurement> measurements,
                                           HrtfProvenance provenance) {
    if (name.empty() || name.size() > 64) return {HrtfError::invalid_name, {}};
    if (!ExternalBinauralFilters::supports_rate(sample_rate)) return {HrtfError::unsupported_sample_rate, {}};
    if (length < ExternalBinauralFilters::min_length || length > ExternalBinauralFilters::max_length)
        return {HrtfError::unsupported_length, {}};
    if (measurements.size() < ExternalBinauralFilters::min_measurements) return {HrtfError::too_few_measurements, {}};
    if (measurements.size() > ExternalBinauralFilters::max_measurements) return {HrtfError::too_many_measurements, {}};
    const std::size_t count = measurements.size();

    // The common onset, and the checks it needs.
    std::uint32_t onset = length;
    double scale = 0;
    for (const auto& m : measurements) {
        if (!std::isfinite(m.azimuth) || !std::isfinite(m.elevation) || std::abs(m.elevation) > 90 ||
            m.left.size() != length || m.right.size() != length)
            return {HrtfError::invalid_values, {}};
        for (const auto ear : {m.left, m.right}) {
            float peak = 0;
            for (const float x : ear) {
                if (!std::isfinite(x)) return {HrtfError::invalid_values, {}};
                peak = std::max(peak, std::abs(x));
            }
            if (!(peak > 0)) return {HrtfError::invalid_values, {}};
            scale = std::max(scale, static_cast<double>(peak));
            const auto first = std::find_if(ear.begin(), ear.end(), [&](float x) { return std::abs(x) >= 0.1 * peak; });
            onset = std::min(onset, static_cast<std::uint32_t>(first - ear.begin()));
        }
    }

    // Density weights and the weighted normal matrix.
    std::vector<std::array<double, 3>> points(count);
    std::vector<std::array<double, components>> harmonics(count);
    for (std::size_t j = 0; j < count; ++j) {
        const double azimuth = std::remainder(measurements[j].azimuth, 360.0);
        const double a = azimuth * std::numbers::pi / 180;
        const double e = measurements[j].elevation * std::numbers::pi / 180;
        points[j] = {std::cos(e) * std::cos(a), std::cos(e) * std::sin(a), std::sin(e)};
        harmonics[j] = detail::sh_sn3d(azimuth, measurements[j].elevation);
    }
    // Use an open 10-degree cap. Coordinate conversion, trigonometry and the
    // dot product can round a boundary pair to either side. Count the rounding
    // band as outside (about 1.2e-12 degrees at this radius), so contraction
    // cannot give equally spaced measurements different integration weights.
    constexpr double boundary = 16 * std::numeric_limits<double>::epsilon();
    const double near = std::cos(density_radius_degrees * std::numbers::pi / 180) + boundary;
    std::vector<double> weights(count);
    double total = 0;
    for (std::size_t j = 0; j < count; ++j) {
        std::size_t neighbours = 0;
        for (std::size_t i = 0; i < count; ++i)
            neighbours += points[i][0] * points[j][0] + points[i][1] * points[j][1] + points[i][2] * points[j][2] > near;
        weights[j] = 1.0 / static_cast<double>(neighbours);
        total += weights[j];
    }
    ublas::bounded_matrix<double, components, components> normal;
    normal.clear();
    for (std::size_t j = 0; j < count; ++j) {
        weights[j] /= total;
        for (std::size_t a = 0; a < components; ++a)
            for (std::size_t b = 0; b < components; ++b)
                normal(a, b) += weights[j] * harmonics[j][a] * harmonics[j][b];
    }
    // Factor once for both ears and all frequencies. The omni component
    // has unit mean square, the largest diagonal in this SN3D basis.
    ublas::permutation_matrix<> permutation(components);
    if (ublas::lu_factorize(normal, permutation)) return {HrtfError::insufficient_coverage, {}};
    for (std::size_t k = 0; k < components; ++k)
        if (!(std::abs(normal(k, k)) > 1e-6)) return {HrtfError::insufficient_coverage, {}};

    const std::size_t size = std::bit_ceil(std::size_t{2} * length), bins = size / 2 + 1;
    const auto first_magnitude = static_cast<std::size_t>(
        std::ceil(magnitude_from_hz * static_cast<double>(size) / sample_rate));
    detail::ShFilterBank bank{length, std::vector<float>(components * length), std::vector<float>(components * length)};
    const auto fft = ear::get_fft_kiss<double>().plan(size);
    const auto work = fft->alloc_workbuf();
    std::vector<double> buffer(size);
    std::vector<Complex> spectrum(bins);
    std::vector<std::complex<float>> spectra(count * bins);
    std::vector<Complex> fitted(components * bins);
    std::array<double, 2> energy{};
    for (std::size_t ear = 0; ear < 2; ++ear) {
        for (std::size_t j = 0; j < count; ++j) {
            const auto response = ear ? measurements[j].right : measurements[j].left;
            std::fill(buffer.begin(), buffer.end(), 0.0);
            // Remove a common scale before storing float spectra. The fit
            // is homogeneous and the reported gain includes this scaling.
            for (std::uint32_t t = 0; t < length; ++t) buffer[(t + size - onset) % size] = response[t] / scale;
            fft->transform_forward(buffer.data(), spectrum.data(), *work);
            for (std::size_t b = 0; b < bins; ++b) spectra[j * bins + b] = std::complex<float>(spectrum[b]);
        }
        for (std::size_t b = 0; b < bins; ++b) {
            ublas::bounded_vector<Complex, components> right_side;
            right_side.clear();
            for (std::size_t j = 0; j < count; ++j) {
                Complex target(spectra[j * bins + b]);
                if (b >= first_magnitude) {
                    Complex previous{};
                    for (std::size_t k = 0; k < components; ++k) previous += harmonics[j][k] * fitted[k * bins + b - 1];
                    target = std::polar(std::abs(target), std::arg(previous));
                }
                for (std::size_t k = 0; k < components; ++k) right_side[k] += weights[j] * harmonics[j][k] * target;
            }
            ublas::lu_substitute(normal, permutation, right_side);
            for (std::size_t k = 0; k < components; ++k) fitted[k * bins + b] = right_side[k];
        }
        auto& out = ear ? bank.right : bank.left;
        for (std::size_t k = 0; k < components; ++k) {
            auto* response = fitted.data() + k * bins;
            response[0].imag(0);
            response[bins - 1].imag(0);
            fft->transform_reverse(response, buffer.data(), *work);
            // Delay by the onset again; what the fit put before time zero
            // wraps to the end of the period and falls outside the length.
            const auto order = static_cast<std::size_t>(std::sqrt(static_cast<double>(k)));
            for (std::uint32_t t = 0; t < length; ++t) {
                const double x = buffer[(t + size - onset) % size] / static_cast<double>(size);
                out[k * length + t] = static_cast<float>(x);
                energy[ear] += x * x / static_cast<double>(2 * order + 1);
            }
        }
    }
    const double diffuse = (energy[0] + energy[1]) / 2;
    if (!(diffuse > 0) || !std::isfinite(diffuse)) return {HrtfError::invalid_values, {}};
    const double gain = 1 / std::sqrt(diffuse);
    for (auto* ear : {&bank.left, &bank.right})
        for (auto& x : *ear) x = static_cast<float>(x * gain);
    return {HrtfError::none,
            std::make_shared<const ExternalBinauralFilters>(std::move(name), std::move(bank), std::move(provenance),
                                                            onset, gain / scale, static_cast<std::uint32_t>(count),
                                                            sample_rate)};
}

} // namespace ooa
