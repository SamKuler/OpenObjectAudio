// SPDX-License-Identifier: Apache-2.0
#include <ooa/mpegh_td.hpp>

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

struct Report {
    unsigned channels{}, rate{}, delay{};
    std::uint64_t units{}, td_units{}, td_channels{}, frames{};
};

Report decode(std::istream& input, std::FILE* output, ooa::mpegh::TdDecoder::Clock clock) {
    ooa::mpegh::TdDecoder decoder(clock);
    ooa::MpeghStream stream;
    std::uint64_t offset{};
    Report report;
    std::uint64_t label{};
    std::vector<std::uint8_t> config;
    std::array<std::uint8_t, 65536> buffer;
    std::size_t have{};
    for (;;) {
        const auto result = ooa::probe_mhas_packet(std::span(buffer).first(have), input.eof());
        if (result.status == ooa::MhasStatus::end) break;
        if (result.status == ooa::MhasStatus::error) throw std::runtime_error(std::string(result.error));
        if (result.status == ooa::MhasStatus::need_input) {
            if (result.required_bytes > buffer.size()) throw std::runtime_error("MHAS packet too large");
            input.read(reinterpret_cast<char*>(buffer.data() + have), result.required_bytes - have);
            if (input.bad()) throw std::runtime_error("MHAS read failed");
            have += input.gcount();
            continue;
        }
        have = 0;
        const auto& p = result.packet;
        const auto start = offset;
        offset += result.consumed_bytes;
        if (p.type == 0 || p.type == 6 || p.type == 7 || p.type == 14) continue;
        if (p.label > 16 || (p.type != 1 && p.type != 2 && p.type != 17))
            throw std::runtime_error("unsupported MHAS packet or label");
        const auto event = stream.push(p, start);
        if (!event.error.empty()) throw std::runtime_error(std::string(event.error));
        if (p.type == 17) continue;
        if (p.type == 1) {
            if (label) {
                if (label != p.label || !std::ranges::equal(config, p.payload))
                    throw std::runtime_error("MPEG-H TD configuration change");
                continue;
            }
            if (auto error = decoder.configure(p.payload); !error.empty())
                throw std::runtime_error(std::string(error));
            label = p.label;
            config.assign(p.payload.begin(), p.payload.end());
            report.channels = decoder.channels();
            report.rate = decoder.sample_rate();
            report.delay = decoder.resampler_delay_samples();
            continue;
        }
        const auto block = decoder.decode(p.payload, event.truncation.value_or(ooa::MpeghTruncation{}));
        if (!block.error.empty())
            throw std::runtime_error("AU " + std::to_string(report.units) + " " + std::string(block.error) +
                                     (block.backend_error ? " " + std::to_string(block.backend_error) : ""));
        static_assert(sizeof(float) == 4 && std::endian::native == std::endian::little);
        if (std::fwrite(block.pcm.data(), sizeof(float), block.pcm.size(), output) != block.pcm.size())
            throw std::runtime_error("PCM write failed");
        report.frames += block.pcm.size() / report.channels;
        ++report.units;
        report.td_units += block.td_mask != 0;
        report.td_channels += std::popcount(block.td_mask);
    }
    if (const auto error = stream.finish(); !error.empty()) throw std::runtime_error(std::string(error));
    if (!report.units) throw std::runtime_error("missing MPEG-H access units");
    return report;
}

} // namespace

int main(int argc, char** argv) {
    const bool playback = argc == 4 && std::string_view(argv[3]) == "--output-48k";
    if (argc != 3 && !playback) {
        std::cerr << "Usage: ooa_mpegh_td_decode INPUT.mhas NEW.f32le [--output-48k]\n";
        return 2;
    }
    std::FILE* output{};
    try {
        std::ifstream input(argv[1], std::ios::binary);
        if (!input) throw std::runtime_error("cannot open MHAS input");
        output = std::fopen(argv[2], "wbx");
        if (!output) throw std::runtime_error("expected a new writable output file");
        using Clock = ooa::mpegh::TdDecoder::Clock;
        const auto report = decode(input, output, playback ? Clock::playback : Clock::core);
        const auto error = std::fclose(output);
        output = nullptr;
        if (error) {
            std::remove(argv[2]);
            throw std::runtime_error("PCM close failed");
        }
        std::cout << R"({"backend":"libmpegh","sample_rate":)" << report.rate
                  << R"(,"resampler_delay_samples":)" << report.delay
                  << R"(,"channels":)" << report.channels << R"(,"access_units":)" << report.units
                  << R"(,"td_access_units":)" << report.td_units
                  << R"(,"td_channel_frames":)" << report.td_channels
                  << R"(,"frames":)" << report.frames << "}\n";
        return std::cout.flush() ? 0 : 1;
    } catch (const std::exception& error) {
        if (output) {
            std::fclose(output);
            std::remove(argv[2]);
        }
        std::cerr << error.what() << '\n';
        return 1;
    }
}
