// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ooa/iamf_reader.hpp"

extern "C" {
#include <oar.h>
}

#include <map>
#include <memory>
#include <optional>
#include <span>

namespace ooa::detail {
struct ShFilterBank;
}

namespace ooa::iamf_detail {

struct ChannelLayout;

struct BinauralGain {
    std::vector<float> db;
    float held_db{};

    void hold(std::uint32_t samples, std::uint32_t begin, std::uint32_t end);
};

// One sub-mix with independent, post-convolution element gains. The caller
// validates the whole frame before staging PCM and advancing the encoders.
class BinauralMix {
public:
    BinauralMix(std::uint32_t block, std::uint32_t longest_filter);
    ~BinauralMix();
    void add(const IamfElementInfo& info, const ChannelLayout* bed, int order, std::uint32_t length,
             const detail::ShFilterBank& external);
    void feed(std::uint32_t element, const float* input, const oar_metadata_t* position);
    void render(const std::optional<quaternion_t>& pose, const std::map<std::uint32_t, BinauralGain>& gains,
                std::span<float> output);

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace ooa::iamf_detail
