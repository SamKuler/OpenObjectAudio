// SPDX-License-Identifier: Apache-2.0
#include <ooa/mpegh_td.hpp>

#include <algorithm>
#include <iterator>
#include <stdexcept>
#include <vector>

int main() {
    // SCE, 32 kHz, one TCX transform at gain 60, line 20 (mpegh_td.py).
    constexpr std::uint8_t config[]{0x0b, 0x29, 0x00, 0x40, 0x00, 0x00, 0x00};
    constexpr std::uint8_t first[]{0xc6, 0x53, 0xc7, 0xe0, 0x76, 0x01, 0xfb, 0x00};
    constexpr std::uint8_t next[]{0x46, 0x53, 0xc3, 0xf8, 0x1d, 0x80, 0x7e, 0xc0};
    ooa::mpegh::TdDecoder decoder;
    if (!decoder.configure(config).empty() || decoder.decode(next).error.empty())
        throw std::runtime_error("a dependent frame needs prediction history");

    std::vector<float> initial;
    for (int pass = 0; pass != 2; ++pass) {
        if (!decoder.configure(config).empty() || decoder.channels() != 1)
            throw std::runtime_error("failed to initialize mono core");
        const auto head = decoder.decode(first);
        if (!head.error.empty() || head.td_mask != 1 || head.pcm.size() != 1024)
            throw std::runtime_error("incomplete first TCX frame");
        if (!pass) initial.assign(head.pcm.begin(), head.pcm.end());
        else if (!std::ranges::equal(head.pcm, initial))
            throw std::runtime_error("history leaked into fresh decoder");
        const auto tail = decoder.decode(next);
        if (!tail.error.empty() || tail.pcm.size() != 1024 || std::ranges::equal(tail.pcm, initial))
            throw std::runtime_error("missing TCX overlap");
        std::vector<std::uint8_t> trailing(std::begin(next), std::end(next));
        trailing.push_back(0);
        const auto failed = decoder.decode(trailing);
        if (failed.error.empty() || !failed.pcm.empty() || decoder.channels() || decoder.decode(next).error.empty())
            throw std::runtime_error("partial AU published samples or history");
    }
}
