// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <ooa/ooa.h>
#include "../renderers/sofa_hrtf.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace cli {

inline std::shared_ptr<const ooa::ExternalBinauralFilters> load_truehd_sofa(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) throw std::runtime_error("cannot open --binaural-sofa file");
    const std::streamoff length = input.tellg();
    if (length <= 0 || length > static_cast<std::streamoff>(ooa::max_sofa_bytes))
        throw std::runtime_error("invalid --binaural-sofa file size");
    std::vector<std::byte> data(static_cast<std::size_t>(length));
    if (!input.seekg(0).read(reinterpret_cast<char*>(data.data()), length))
        throw std::runtime_error("cannot read --binaural-sofa file");

    auto result = ooa::load_sofa_hrtf(data, "sofa");
    using enum ooa::HrtfError;
    switch (result.error) {
        case none: return result.filters;
        case unsupported_sample_rate: throw std::runtime_error("SOFA responses require 48 or 96 kHz");
        case unsupported_length: throw std::runtime_error("SOFA responses require 16 to 2048 taps");
        case unsupported_delay: throw std::runtime_error("SOFA Data.Delay must be zero");
        case insufficient_coverage: throw std::runtime_error("SOFA directions cannot resolve third-order components");
        case too_few_measurements:
        case too_many_measurements: throw std::runtime_error("SOFA requires 16 to 16384 measurements");
        case unsupported_orientation: throw std::runtime_error("SOFA listener must face +X with +Z up");
        case unsupported_receivers: throw std::runtime_error("SOFA requires a left and right ear");
        case invalid_values: throw std::runtime_error("invalid SOFA directions or impulse responses");
        default: throw std::runtime_error("expected a SimpleFreeFieldHRIR SOFA file with FIR responses");
    }
}

// The owner stays alive through truehd_create, which copies both planes.
inline void use_truehd_sofa(ooa_truehd_config& config, const ooa::ExternalBinauralFilters& filters) {
    config.required_flags |= OOA_TRUEHD_EXTERNAL_FILTERS;
    config.binaural_left_acn = filters.bank().left.data();
    config.binaural_right_acn = filters.bank().right.data();
    config.binaural_values_per_ear = static_cast<std::uint32_t>(filters.bank().left.size());
    config.binaural_sample_rate = filters.set().sample_rate;
}

} // namespace cli
