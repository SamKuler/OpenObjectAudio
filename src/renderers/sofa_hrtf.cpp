// SPDX-License-Identifier: Apache-2.0
#include "sofa_hrtf.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <numbers>
#include <string_view>
#include <vector>

#if defined(OOA_HAVE_MYSOFA)
#include <boost/hash2/sha2.hpp>
#include <mysofa.h>
#endif

namespace ooa {

#if !defined(OOA_HAVE_MYSOFA)

ExternalFiltersResult load_sofa_hrtf(std::span<const std::byte>, std::string) {
    return {HrtfError::unavailable, {}};
}

#else

namespace {

constexpr std::size_t max_text = 512;

struct Free {
    void operator()(MYSOFA_HRTF* hrtf) const noexcept { mysofa_free(hrtf); }
};

std::string_view attribute(MYSOFA_ATTRIBUTE* list, const char* name) {
    for (auto* a = list; a; a = a->next)
        if (a->name && a->value && std::strcmp(a->name, name) == 0) return a->value;
    return {};
}

std::string text(MYSOFA_ATTRIBUTE* list, const char* name) {
    const auto value = attribute(list, name);
    return std::string(value.substr(0, max_text));
}

bool starts_with(std::string_view value, std::string_view prefix) {
    return value.size() >= prefix.size() && value.substr(0, prefix.size()) == prefix;
}

// One coordinate triplet of an I,C or M,C array, spherical (degrees) or
// cartesian, as a cartesian vector; nothing for any other form. An array
// without a Type takes `fallback`'s (AES69: ListenerUp follows ListenerView).
bool triplet(const MYSOFA_ARRAY& array, std::size_t index, std::array<double, 3>& out,
             const MYSOFA_ARRAY* fallback = nullptr) {
    if (!array.values || array.elements < 3 * (index + 1)) return false;
    auto type = attribute(array.attributes, "Type");
    const auto* units_from = &array;
    if (type.empty() && fallback) {
        type = attribute(fallback->attributes, "Type");
        units_from = fallback;
    }
    const double a = array.values[3 * index], b = array.values[3 * index + 1], c = array.values[3 * index + 2];
    if (!std::isfinite(a) || !std::isfinite(b) || !std::isfinite(c)) return false;
    if (type == "cartesian") {
        out = {a, b, c};
        return true;
    }
    if (type == "spherical" && starts_with(attribute(units_from->attributes, "Units"), "degree")) {
        const double az = a * std::numbers::pi / 180, el = b * std::numbers::pi / 180;
        out = {c * std::cos(el) * std::cos(az), c * std::cos(el) * std::sin(az), c * std::sin(el)};
        return true;
    }
    return false;
}

bool along(const std::array<double, 3>& v, double x, double y, double z) {
    const double norm = std::hypot(v[0], v[1], v[2]);
    return norm > 0 && std::abs(v[0] / norm - x) < 1e-4 && std::abs(v[1] / norm - y) < 1e-4 &&
           std::abs(v[2] / norm - z) < 1e-4;
}

} // namespace

ExternalFiltersResult load_sofa_hrtf(std::span<const std::byte> file, std::string name) {
    if (name.empty() || name.size() > 64) return {HrtfError::invalid_name, {}};
    if (file.empty() || file.size() > max_sofa_bytes) return {HrtfError::invalid_file, {}};
    int error = MYSOFA_OK;
    const std::unique_ptr<MYSOFA_HRTF, Free> hrtf(
        mysofa_load_data(reinterpret_cast<const char*>(file.data()), file.size(), &error));
    if (!hrtf || error != MYSOFA_OK) return {HrtfError::invalid_file, {}};
    auto* attributes = hrtf->attributes;
    if (attribute(attributes, "Conventions") != "SOFA" ||
        attribute(attributes, "SOFAConventions") != "SimpleFreeFieldHRIR" ||
        attribute(attributes, "DataType") != "FIR")
        return {HrtfError::unsupported_conventions, {}};
    const auto& h = *hrtf;
    // The filter bank consumes a contiguous impulse response per ear
    // and measurement. Equal element counts need not imply this axis order.
    if (attribute(h.DataIR.attributes, "DIMENSION_LIST") != "M,R,N")
        return {HrtfError::unsupported_conventions, {}};
    error = mysofa_check(hrtf.get());
    if (error == MYSOFA_INVALID_FORMAT || error == MYSOFA_INVALID_COORDINATE_TYPE)
        return {HrtfError::unsupported_orientation, {}};
    if (error == MYSOFA_RECEIVERS_WITH_RCI_SUPPORTED || error == MYSOFA_RECEIVERS_WITH_CARTESIAN_SUPPORTED ||
        error == MYSOFA_INVALID_RECEIVER_POSITIONS)
        return {HrtfError::unsupported_receivers, {}};
    if (error != MYSOFA_OK) return {HrtfError::unsupported_conventions, {}};

    if (h.N < ExternalBinauralFilters::min_length || h.N > ExternalBinauralFilters::max_length)
        return {HrtfError::unsupported_length, {}};
    if (h.M < ExternalBinauralFilters::min_measurements) return {HrtfError::too_few_measurements, {}};
    if (h.M > ExternalBinauralFilters::max_measurements) return {HrtfError::too_many_measurements, {}};
    if (!h.DataIR.values || h.DataIR.elements != h.M * h.R * h.N || !h.SourcePosition.values ||
        h.SourcePosition.elements != 3 * h.M)
        return {HrtfError::invalid_file, {}};
    // Check the floating-point file value before converting it to an integer clock.
    if (!h.DataSamplingRate.values || h.DataSamplingRate.elements != 1 ||
        !ExternalBinauralFilters::supports_rate(h.DataSamplingRate.values[0]))
        return {HrtfError::unsupported_sample_rate, {}};
    const auto sample_rate = static_cast<std::uint32_t>(h.DataSamplingRate.values[0]);
    if (h.DataDelay.values)
        for (unsigned i = 0; i < h.DataDelay.elements; ++i)
            if (h.DataDelay.values[i] != 0.0f) return {HrtfError::unsupported_delay, {}};
    if (h.ListenerUp.values) {
        const auto axes = attribute(h.ListenerUp.attributes, "DIMENSION_LIST");
        const auto count = axes == "I,C" ? 1u : axes == "M,C" ? h.M : 0u;
        if (!count || h.ListenerUp.elements != 3 * count) return {HrtfError::unsupported_orientation, {}};
        for (unsigned i = 0; i < count; ++i) {
            std::array<double, 3> up{};
            if (!triplet(h.ListenerUp, i, up, &h.ListenerView) || !along(up, 0, 0, 1))
                return {HrtfError::unsupported_orientation, {}};
        }
    }
    std::array<double, 3> view{};
    if (h.ListenerView.values && (!triplet(h.ListenerView, 0, view) || !along(view, 1, 0, 0)))
        return {HrtfError::unsupported_orientation, {}};

    // R,C,I or R,C,M with the same position throughout (mysofa_check).
    const auto& receivers = h.ReceiverPosition;
    if (!receivers.values || receivers.elements < 6 || receivers.elements % 6 ||
        attribute(receivers.attributes, "Type") != "cartesian")
        return {HrtfError::unsupported_receivers, {}};
    const std::size_t stride = receivers.elements / 6;
    const float y0 = receivers.values[1 * stride], y1 = receivers.values[4 * stride];
    if (!std::isfinite(y0) || !std::isfinite(y1) || y0 == y1) return {HrtfError::unsupported_receivers, {}};
    const std::size_t left = y0 > y1 ? 0 : 1;

    std::vector<HrtfMeasurement> measurements(h.M);
    for (std::size_t m = 0; m < h.M; ++m) {
        std::array<double, 3> v{};
        if (!triplet(h.SourcePosition, m, v) || !(std::hypot(v[0], v[1], v[2]) > 0))
            return {HrtfError::invalid_values, {}};
        auto& out = measurements[m];
        out.azimuth = std::atan2(v[1], v[0]) * 180 / std::numbers::pi;
        out.elevation = std::atan2(v[2], std::hypot(v[0], v[1])) * 180 / std::numbers::pi;
        const float* data = h.DataIR.values + m * h.R * h.N;
        out.left = {data + left * h.N, h.N};
        out.right = {data + (1 - left) * h.N, h.N};
    }
    boost::hash2::sha2_256 digest;
    digest.update(file.data(), file.size());
    HrtfProvenance provenance{boost::hash2::to_string(digest.result()),
                              text(attributes, "SOFAConventions") + " " + text(attributes, "SOFAConventionsVersion"),
                              text(attributes, "Title"),
                              text(attributes, "DatabaseName"),
                              text(attributes, "ListenerShortName"),
                              text(attributes, "Organization"),
                              text(attributes, "License"),
                              text(attributes, "References")};
    return fit_external_filters(std::move(name), sample_rate, h.N, measurements, std::move(provenance));
}

#endif

} // namespace ooa
