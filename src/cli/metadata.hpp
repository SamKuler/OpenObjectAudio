// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "media.hpp"
#include "speaker_json.hpp"
#include <ooa/ooa.h>
#include <boost/json.hpp>
#include <ostream>

namespace cli {
namespace json = boost::json;
template <class T> T sized() {
    T result{};
    result.struct_size = sizeof(T);
    return result;
}
void require(ooa_status status, const char *operation);
bool supports(const ooa_api_v1& api, uint32_t feature, uint32_t required_flags = 0);
json::value timestamp(ooa_time);
json::value valid_range(ooa_range);
json::value slot(const ooa_slot &);
json::object ear(uint32_t channel);
json::array speaker_list(ooa_array);
json::array hoa_components(const ooa_element_view &);
std::string hex_bytes(const uint8_t *bytes, uint64_t count);
json::object configuration(const ooa_stream_config &, uint64_t accepted_epoch);
json::object frame_metadata(const ooa_api_v1 &, const ooa_frame *, const ooa_frame_info &,
                            std::vector<Plane> &);
json::object diagnostic(const ooa_diagnostic &);
// Whether a file is a raw IA sequence (starts with an IA sequence header OBU).
bool is_iamf(const std::filesystem::path &path);
// One JSONL row; throws when the stream fails.
void emit(std::ostream &out, json::object row);
} // namespace cli
