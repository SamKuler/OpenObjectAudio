// SPDX-License-Identifier: Apache-2.0
// IAMF in the CLI, raw or as an IAMF track of an ISO base media file: tracks,
// the mix presentation catalogue, inspect, and render through the IAMF
// adapter and the OAR renderer.
#pragma once
#include "metadata.hpp"
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace cli {
struct IamfRequest {
    std::string command, input, output, target;
    std::optional<std::uint32_t> presentation;
    std::optional<unsigned> stream; // The MP4 track index; a raw file has stream 0.
    bool overwrite{};
    std::string binaural_filters; // Empty for each element's own.
    bool movie{};
};
// The target names render accepts for IAMF input.
bool iamf_target(const std::string &name);
// Whether an ISO base media file has an IAMF sample entry.
bool iamf_mp4(const std::filesystem::path &input);
std::vector<json::object> iamf_tracks(const std::filesystem::path &input);
void iamf_presentations(const IamfRequest &request);
void iamf_consume(const IamfRequest &request);
json::object iamf_capabilities();
} // namespace cli
