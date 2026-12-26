// SPDX-License-Identifier: Apache-2.0
// ADM/BW64 file and programme catalogues, per-programme inspection and rendering.
#pragma once
#include "metadata.hpp"
#include <array>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace cli {
struct AdmInput {
    std::filesystem::path path;
    std::optional<std::string> transport_id; // Required for each file in a multi-transport presentation.
};
struct AdmCartesian {
    const char *name;
    uint32_t render_flags, abi_minor;
};
struct AdmMatrixControls {
    uint32_t flags{}; // Literal phase can be enabled without variable bindings.
    std::map<std::string, std::string> variables;
};
inline constexpr std::array<const char *, OOA_ADM_PARAMETER_COUNT> adm_parameter_names{
    "gain", "mute", "azimuth", "elevation", "distance", "X", "Y", "Z"};
using AdmObjectControls = std::map<std::pair<std::string, uint32_t>, double>;
struct AdmRequest {
    std::string command, output, target;
    std::vector<AdmInput> inputs; // Positional file first, then --adm-input files in command-line order.
    std::optional<std::string> programme; // audioProgrammeID; none selects the reader's default.
    bool overwrite{};
    // audioObjectIDs presented instead of their complementary groups' defaults.
    std::vector<std::string> complementary;
    std::string binaural_filters; // Empty for the default.
    uint32_t xml_selection{}; // OOA_ADM_SELECT_* or zero for the reader's default.
    double hoa_playback_distance_m{}; // Zero leaves the playback radius unspecified.
    AdmCartesian cartesian;
    AdmMatrixControls matrix_controls;
    AdmObjectControls object_controls;
};
bool has_adm_matrix(const ooa_api_v1 &api);
bool has_adm_matrix_timing(const ooa_api_v1 &api);
bool has_adm_matrix_dynamic(const ooa_api_v1 &api);
bool has_adm_object_controls(const ooa_api_v1 &api);
// Whether a RIFF, RF64 or BW64 WAVE file carries ADM metadata: an axml, bxml,
// sxml or chna chunk. A plain WAVE file has none and stays with the container path.
bool adm_wave(const std::filesystem::path &path);
void adm_transports(const ooa_api_v1 &api, const AdmRequest &request);
void adm_tracks(const ooa_api_v1 &api, const AdmRequest &request);
void adm_programmes(const ooa_api_v1 &api, const AdmRequest &request);
void adm_consume(const ooa_api_v1 &api, const AdmRequest &request);
} // namespace cli
