// SPDX-License-Identifier: Apache-2.0
// ADM/BW64 files in the CLI through libooa's C reader: the programme catalogue,
// the physical tracks with their CHNA rows and TrackUIDs, inspect, and render
// through the scene renderer.
#pragma once
#include "metadata.hpp"
#include <filesystem>
#include <optional>
#include <string>

namespace cli {
struct AdmRequest {
    std::string command, input, output, target;
    std::optional<std::string> programme; // audioProgrammeID; none selects the reader's default.
    bool overwrite{};
};
// Whether a RIFF, RF64 or BW64 WAVE file carries ADM metadata: an axml, bxml,
// sxml or chna chunk. A plain WAVE file has none and stays with the container path.
bool adm_wave(const std::filesystem::path &path);
void adm_tracks(const ooa_api_v1 &api, const AdmRequest &request);
void adm_programmes(const ooa_api_v1 &api, const AdmRequest &request);
void adm_consume(const ooa_api_v1 &api, const AdmRequest &request);
} // namespace cli
