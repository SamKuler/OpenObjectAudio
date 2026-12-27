// SPDX-License-Identifier: Apache-2.0
// Standalone TrueHD encoder using ICL Forge b2621749.
#include <iclforge/truehd/encoder/layout.hpp>
#include <iclforge/truehd/io/evolution.hpp>

#include <array>
#include <cstdint>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

int main(int, char** argv) try {
    using namespace iclforge::truehd;
    const auto scale = std::stoul(argv[1]);
    constexpr int period = 3072;
    constexpr int frames = 7 * period - 15;
    std::array<std::vector<std::byte>, 7> records;
    for (auto& record : records) {
        const int high = std::cin.get();
        const int low = std::cin.get();
        if (!std::cin) return 1;
        record.resize(256 * high + low);
        if (!std::cin.read(reinterpret_cast<char*>(record.data()), record.size())) return 1;
    }

    EncoderConfig config;
    config.channels = 8;
    config.object_channels = 12;
    config.object_layout = ObjectLayout::kBedMatrices;
    config.sample_rate = 96000;
    config.restart_interval_units = 38;
    config.verify = true;
    config.object_meaning.dyn_object_only = true;
    config.object_meaning.lfe_present = true;
    config.extra_data = oamd_extra_data([&](std::uint64_t index, int offset) {
        // The next update would fall inside the last AU's encoder padding.
        if (index * period >= frames) return std::vector<std::byte>{};
        const auto& bytes = records.at(index);
        const auto parsed = parse_evolution_frame(bytes).value();
        const auto& stamp = parsed.payloads.at(0).config;
        if (stamp.sample_offset.value_or(0) * scale != static_cast<std::uint64_t>(offset) ||
            stamp.duration.value() * scale != period ||
            stamp.sample_offset.has_value() != (offset != 0))
            throw std::runtime_error("Evolution fields disagree with the encoder's OAMD schedule");
        return bytes;
    }, 80, period);
    auto encoder = Encoder::create(config);
    if (!encoder) throw std::runtime_error(std::string(encoder.error().detail));
    std::vector<std::int32_t> pcm(frames * config.object_channels);
    if (!std::cin.read(reinterpret_cast<char*>(pcm.data()), pcm.size() * sizeof(pcm[0]))) return 1;
    const auto write = [](const auto& result) {
        if (!result) throw std::runtime_error(std::string(result.error().detail));
        for (const auto& unit : *result)
            std::cout.write(reinterpret_cast<const char*>(unit.bytes.data()), unit.bytes.size());
    };
    write(encoder->encode(pcm));
    write(encoder->flush());
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
